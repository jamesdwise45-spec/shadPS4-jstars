// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// rules_1v1_test.cpp -- host test of src/jstars/netplay/rules_1v1.h, the 1 vs 1 offer for a 2-player room: the settings, the wire, the
// agreement (basic cases and random loss / reordering / duplication), whole fights (host start, start-to-build delays, closes on one side,
// late opens, the give-up, the latch, the reports), the room write (prepare_room) with the predicted fighter map, and the start gate's
// scope, pre-plan block and field races. No game, no GPU.
#include "../rules_1v1.h"
#include "../ownership.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <random>
#include <algorithm>
#include <vector>

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace JStars::Netplay;
using namespace JStars::Netplay::OneVsOne;

// ---- 1. settings ----
static void test_settings()
{
    CHECK(switch_on(nullptr) && switch_on("") && switch_on("1") && switch_on("yes") && !switch_on("0") && switch_on("00"));
    CHECK(mode_from(nullptr) == TWO && mode_from("") == TWO && mode_from("2v2") == TWO && mode_from("2") == TWO && mode_from("1v2") == TWO);
    CHECK(mode_from("1v1") == ONE && mode_from("1V1") == ONE && mode_from("1") == ONE && mode_from("1v1x") == TWO && mode_from("11") == TWO);
    CHECK(host_mode(nullptr, "1v1") == ONE && host_mode("0", "1v1") == TWO && host_mode("1", nullptr) == TWO && host_mode("", "2v2") == TWO);
    CHECK(!std::strcmp(tag_text(ONE), "1v1") && !std::strcmp(tag_text(TWO), "2v2"));
    PickRule::Pick by[4];
    by[0].mode = PickRule::TOGETHER; by[0].room = true;
    force_versus(by);
    CHECK(PickRule::agreed_mode(by) == PickRule::VERSUS);
    by[0].mode = PickRule::VERSUS; by[0].room = true; force_versus(by); CHECK(PickRule::agreed_mode(by) == PickRule::VERSUS);
}

// ---- 2. wire ----
static void test_wire()
{
    for (int f = 0; f < 4; f++)
        for (int mo = 0; mo < 2; mo++) {
            Msg m; m.session = 0xA1B2C3D4u; m.rev = 0x1234; m.mode = (Mode)mo; m.ack = f & 1; m.off = (f & 2) != 0;
            uint8_t b[kMsgLen]; encode(m, b);
            Msg d; CHECK(decode(b, kMsgLen, &d));
            CHECK(d.session == m.session && d.rev == m.rev && d.mode == m.mode && d.ack == m.ack && d.off == m.off);
            for (size_t n = 0; n < kMsgLen; n++) CHECK(!decode(b, n, &d));
            for (size_t i = 0; i < kMsgLen; i++)
                for (int bit = 0; bit < 8; bit++) { uint8_t c[kMsgLen]; std::memcpy(c, b, kMsgLen); c[i] ^= (uint8_t)(1 << bit); CHECK(!decode(c, kMsgLen, &d)); }
        }
    Msg d; uint8_t b[kMsgLen];
    Msg z; z.session = 0; z.rev = 1; encode(z, b); CHECK(!decode(b, kMsgLen, &d));   // tag 0
    Msg r0; r0.session = 5; r0.rev = 0; encode(r0, b); CHECK(!decode(b, kMsgLen, &d));   // rev 0
    Msg ok; ok.session = 5; ok.rev = 1; encode(ok, b);
    { uint8_t c[kMsgLen]; std::memcpy(c, b, kMsgLen); c[8] = 2; c[10] = 0x4F; for (size_t i = 0; i < kMsgLen - 1; i++) c[10] ^= c[i]; CHECK(!decode(c, kMsgLen, &d)); }   // mode 2
    { uint8_t c[kMsgLen]; std::memcpy(c, b, kMsgLen); c[9] |= 4; c[10] = 0x4F; for (size_t i = 0; i < kMsgLen - 1; i++) c[10] ^= c[i]; CHECK(!decode(c, kMsgLen, &d)); }   // reserved flag
    std::mt19937 r(7); int passed = 0;
    for (int i = 0; i < 20000; i++) { uint8_t g[kMsgLen]; for (auto& x : g) x = (uint8_t)r(); if (decode(g, kMsgLen, &d)) passed++; }
    CHECK(passed == 0);
}

// ---- 2. the agreement ----
struct Pair {
    ModeLink h, j;
    void open(uint32_t s, bool hon, bool jon, Mode choice, uint64_t now) { h.open(s, true, hon, now); j.open(s, false, jon, now); h.set_choice(choice); }
};
static void deliver(ModeLink& from, ModeLink& to, uint64_t now) { Msg m; if (from.take(now, &m)) { uint8_t b[kMsgLen]; encode(m, b); to.receive_bytes(b, kMsgLen, now); } }

static void test_agreement_basic()
{
    const uint32_t S = 0x1234;
    {   // 1 vs 1 offered, both on: blocked until the ack, then both 1 vs 1
        Pair p; p.open(S, true, true, ONE, 0);
        CHECK(p.h.block_start(0) && p.h.applied(0) == TWO && p.j.applied(0) == TWO);
        deliver(p.h, p.j, 0);
        CHECK(p.j.applied(0) == ONE && p.h.applied(1) == TWO && p.h.block_start(1));
        deliver(p.j, p.h, 1);
        CHECK(p.h.applied(2) == ONE && !p.h.block_start(2) && p.j.applied(2) == ONE);
        CHECK(!p.h.block_start(1 + kFreshMs) && p.h.block_start(2 + kFreshMs) && p.h.applied(2 + kFreshMs) == ONE);   // a stale ack holds the start again
        CHECK(p.h.applied(1 + kHoldMs) == ONE && p.h.applied(2 + kHoldMs) == TWO && p.h.applied_until(2) == 2 + kHoldMs);   // no ack for kHoldMs: 2 vs 2
        CHECK(p.h.link_block(2 + kFreshMs) && !p.h.hard_block(2 + kFreshMs));   // the link's own wait, not a hard block
        CHECK(p.j.applied(kHoldMs - 1) == ONE && p.j.applied(kHoldMs) == TWO && p.j.applied_until(0) == kHoldMs);       // the joiner's 1v1 expires without offers
        deliver(p.h, p.j, 600); deliver(p.j, p.h, 600 + kAckLateMs - 1); CHECK(!p.h.block_start(600 + kFreshMs));
        // an ack held back past kAckLateMs (a netplay match sends nothing) is dropped: a fresh ack means a fresh hold on the joiner
        { Pair q; q.open(S, true, true, ONE, 0); deliver(q.h, q.j, 0); Msg a; CHECK(!q.j.take(kAckLateMs, &a) && q.h.acked_rev() == 0 && !q.j.take(kAckLateMs + 1, &a)); }
        Msg m; CHECK(!p.j.take(3, &m));
        CHECK(!p.h.take(3, &m) && !p.h.take(1099, &m) && p.h.take(1100, &m) && m.rev == p.h.rev() && m.mode == ONE && !m.ack);   // resend every kResendMs
    }
    {   // 2 vs 2 (the default): no block at all, both 2 vs 2
        Pair p; p.open(S, true, true, TWO, 0);
        CHECK(!p.h.block_start(0) && p.h.applied(0) == TWO);
        deliver(p.h, p.j, 0); deliver(p.j, p.h, 0);
        CHECK(p.h.applied(0) == TWO && p.j.applied(0) == TWO && !p.h.block_start(0));
        // after the first ack of a 2 vs 2 offer nothing more is sent (the joiner's 2 vs 2 never expires)
        Msg m; int sent = 0; for (uint64_t t = 1; t < 60000; t += 10) { if (p.h.take(t, &m)) sent++; if (p.j.take(t, &m)) sent++; }
        CHECK(sent == 0 && p.j.applied(60000) == TWO && p.h.applied(60000) == TWO);
        p.h.close(60000); p.j.close(60000); CHECK(!p.h.block_start(60000));   // no cooldown either
    }
    {   // 2 vs 2 with the first ack lost: the offer goes on until one comes back, then stops
        Pair p; p.open(S, true, true, TWO, 0);
        Msg m; CHECK(p.h.take(0, &m)); CHECK(!p.h.take(499, &m) && p.h.take(500, &m) && p.h.take(1000, &m));
        uint8_t b[kMsgLen]; encode(m, b); p.j.receive_bytes(b, kMsgLen, 1000); deliver(p.j, p.h, 1000);
        CHECK(!p.h.take(1500, &m) && !p.h.take(9000, &m));
    }
    {   // the joiner's switch off: its ack says so, both 2 vs 2, the block opens
        Pair p; p.open(S, true, false, ONE, 0);
        deliver(p.h, p.j, 0); CHECK(p.j.applied(0) == TWO);
        deliver(p.j, p.h, 0); CHECK(p.h.peer_off() && p.h.applied(0) == TWO && !p.h.block_start(0));
    }
    {   // the host's switch off: it never offers 1 vs 1
        Pair p; p.open(S, false, true, ONE, 0);
        CHECK(p.h.choice() == TWO && !p.h.block_start(0));
        deliver(p.h, p.j, 0); deliver(p.j, p.h, 0);
        CHECK(p.h.applied(0) == TWO && p.j.applied(0) == TWO);
    }
    {   // another link's messages change nothing; a joiner's message never acts as the host's (and back)
        Pair p; p.open(S, true, true, ONE, 0);
        Msg m; CHECK(p.h.take(0, &m));
        m.session = S + 1; CHECK(!p.j.receive(m, 0) && p.j.held_rev() == 0);
        m.session = S; m.ack = true; CHECK(!p.j.receive(m, 0) && p.j.held_rev() == 0);
        Msg a; a.session = S; a.rev = p.h.rev(); a.mode = ONE; a.ack = false; CHECK(!p.h.receive(a, 0) && p.h.applied(0) == TWO);
        a.ack = true; a.rev = (uint16_t)(p.h.rev() + 1); CHECK(!p.h.receive(a, 0) && p.h.applied(0) == TWO);
    }
    {   // a change of choice: a new rev; blocked again until the new ack; a late duplicate of the old rev does not bring 1 vs 1 back
        Pair p; p.open(S, true, true, ONE, 0);
        deliver(p.h, p.j, 0); deliver(p.j, p.h, 0); CHECK(p.h.applied(0) == ONE);
        p.h.set_choice(TWO);
        CHECK(p.h.applied(1) == TWO && p.h.block_start(1) && p.j.applied(1) == ONE);
        deliver(p.h, p.j, 1); CHECK(p.j.applied(1) == TWO);
        deliver(p.j, p.h, 1); CHECK(!p.h.block_start(1) && p.h.applied(1) == TWO);
        Msg old; old.session = S; old.rev = 2; old.mode = ONE; CHECK(p.j.receive(old, 2) && p.j.applied(2) == TWO);
    }
    {   // close: both keep the agreed mode kHoldMs (the joiner from the host's last offer); the host's cooldown outlasts it, also on a new link
        Pair p; p.open(S, true, true, ONE, 0);
        deliver(p.h, p.j, 0); deliver(p.j, p.h, 0);
        p.h.close(1000); p.j.close(1000);
        CHECK(!p.h.is_open() && p.h.applied(1000) == ONE && p.h.applied(1000 + kHoldMs) == TWO && p.h.applied_until(1000) == 1000 + kHoldMs);
        CHECK(p.j.applied(kHoldMs - 1) == ONE && p.j.applied(kHoldMs) == TWO);
        CHECK(p.h.block_start(1000) && p.h.block_start(1000 + kCooldownMs - 1) && !p.h.block_start(1000 + kCooldownMs));
        CHECK(p.h.hard_block(1000) && !p.h.link_block(1000));   // the cooldown is a hard block (the gate holds every Cross)
        p.h.open(S + 1, true, true, 1001); p.j.open(S + 1, false, true, 1001);
        // an open link answers alone: no ack (host) or no offer (joiner) yet is 2 vs 2, never the old link's keep
        CHECK(p.h.block_start(1001) && p.h.hard_block(1001) && p.h.applied(1001) == TWO && p.j.applied(1001) == TWO);
        p.h.set_choice(ONE); deliver(p.h, p.j, 1002); CHECK(p.j.applied(1002) == ONE && p.h.applied(1002) == TWO);
        deliver(p.j, p.h, 1003); CHECK(p.h.applied(1003) == ONE && p.h.block_start(1003) && !p.h.link_block(1003));   // agreed; the cooldown still runs
        CHECK(p.h.hard_block(1000 + kCooldownMs - 1) && !p.h.hard_block(1000 + kCooldownMs));
        ModeLink t; t.open(S, true, true, 0); t.close(5); CHECK(!t.block_start(5));
    }
    {   // the joiner's link closed first: its acks stop and the host's start is held again after kFreshMs; the joiner keeps 1v1 kHoldMs
        Pair p; p.open(S, true, true, ONE, 0);
        deliver(p.h, p.j, 0); deliver(p.j, p.h, 10);
        CHECK(!p.h.block_start(10) && p.h.applied(10) == ONE);
        p.j.close(100); CHECK(p.j.applied(100) == ONE && p.j.applied(kHoldMs) == TWO);
        for (uint64_t t = 100; t < 10000; t += 100) deliver(p.h, p.j, t);
        CHECK(!p.h.block_start(10 + kFreshMs) && p.h.block_start(11 + kFreshMs) && p.h.block_start(9999) && p.h.link_block(9999));
    }
    {   // the built reports and the start check
        Pair p; p.open(S, true, true, ONE, 0);
        p.h.set_built(3, ONE, 0); p.j.set_built(3, TWO, 0);
        Report r; uint8_t b[kReportLen];
        CHECK(p.h.take_report(0, &r)); encode_report(r, b); CHECK(p.j.receive_report_bytes(b, kReportLen));
        CHECK(p.j.take_report(0, &r)); encode_report(r, b); CHECK(p.h.receive_report_bytes(b, kReportLen));
        CHECK(!p.h.take_report(1, &r) && p.h.take_report(kResendMs, &r));
        Mode hm = TWO, jm = TWO, x = TWO;
        CHECK(p.h.peer_built(3, &jm) && jm == TWO && p.j.peer_built(3, &hm) && hm == ONE && !p.h.peer_built(4, &x));
        CHECK(start_check(ONE, true, jm) && start_check(TWO, true, hm));   // both refuse
        CHECK(!start_check(ONE, true, ONE) && !start_check(TWO, true, TWO) && !start_check(TWO, false, TWO) && start_check(ONE, false, TWO));
        Report z; z.session = 0; encode_report(z, b); Report d; CHECK(!decode_report(b, kReportLen, &d));
        Report o; o.session = S + 1; o.match = 3; o.mode = TWO; CHECK(!p.h.receive_report(o));   // another link's
        for (size_t i = 0; i < kReportLen; i++) { encode_report(r, b); b[i] ^= 0x10; CHECK(!decode_report(b, kReportLen, &d)); }
        // the report goes only until this PC's session start
        p.h.mark_started(); CHECK(!p.h.report_pending() && !p.h.take_report(5000, &r) && !p.h.take_report(60000, &r));
        // a build before the next match is armed (labelled 3) is relabelled 4 at the arm and sent at once; the peer keeps the newer
        p.h.set_built(3, ONE, 6000); CHECK(p.h.take_report(6000, &r) && r.match == 3);
        CHECK(p.h.relabel(4, 6100) && p.h.take_report(6100, &r) && r.match == 4 && !p.h.relabel(4, 6200));
        encode_report(r, b); CHECK(p.j.receive_report_bytes(b, kReportLen) && p.j.peer_built(4, &hm) && hm == ONE && !p.j.peer_built(3, &hm));
        Mode own = TWO; CHECK(p.h.own_built(4, &own) && own == ONE);
        p.h.mark_started(); CHECK(!p.h.relabel(5, 7000) && p.h.own_built(4, &own));   // a build a start has used is not the next match's
    }
    {   // the latch
        FightLatch l;
        CHECK(l.take(true, ONE) == ONE && l.take(false, TWO) == TWO);   // nothing latched: the mode now
        l.room(TWO, 0); l.cross(ONE, 100); l.room(ONE, 200); CHECK(l.take(true, TWO) == ONE);   // the host: its Cross
        l.room(ONE, 0); l.room(TWO, 50); CHECK(l.take(false, ONE) == TWO);                      // the joiner: its last room frame
        l.cross(ONE, 0); l.room(TWO, kLatchMs + 1); CHECK(l.take(true, ONE) == TWO);            // an old Cross does not count
        CHECK(l.take(true, TWO) == TWO);                                                        // cleared
        // fight() is this fight's latch: the pending one before the builder, the taken one after it, never the live mode
        FightLatch f; CHECK(f.fight(true, ONE) == ONE);                                          // nothing yet: the mode now
        f.room(ONE, 0); f.cross(ONE, 10); CHECK(f.fight(true, TWO) == ONE);                      // before the builder
        CHECK(f.take(true, TWO) == ONE && f.fight(true, TWO) == ONE && f.fight(false, TWO) == ONE);   // after it (the link said 2 vs 2 since)
        f.room(TWO, 20); CHECK(f.fight(false, ONE) == TWO && f.take(false, ONE) == TWO && f.fight(false, ONE) == TWO);
    }
    {   // the refusal path: a Cross the Circle exemption lets through the open link's wait (the joiner has the offer, its ack is still
        // on its way): the host builds 2 vs 2, the joiner 1 vs 1; both report, both PCs' own checks refuse (each sends the handshake Cancel)
        Pair p; p.open(S, true, true, ONE, 0);
        FightLatch hl, jl;
        deliver(p.h, p.j, 0);
        CHECK(p.h.link_block(10) && !p.h.hard_block(10));   // the gate's kind 1: a Cross within 10 s of a Circle passes
        hl.room(p.h.applied(10), 10); hl.cross(p.h.applied(10), 10); jl.room(p.j.applied(20), 20);
        const Mode hb = hl.take(true, p.h.applied(30)), jb = jl.take(false, p.j.applied(30));
        CHECK(hb == TWO && jb == ONE);
        deliver(p.j, p.h, 40);   // the ack lands after the start: too late for this fight
        p.h.set_built(7, hb, 50); p.j.set_built(7, jb, 50);
        Report r; uint8_t b[kReportLen];
        CHECK(p.h.take_report(50, &r)); encode_report(r, b); CHECK(p.j.receive_report_bytes(b, kReportLen));
        CHECK(p.j.take_report(50, &r)); encode_report(r, b); CHECK(p.h.receive_report_bytes(b, kReportLen));
        Mode hp = TWO, jp = TWO; Mode ho = TWO, jo = TWO;
        CHECK(p.h.own_built(7, &ho) && p.h.peer_built(7, &hp) && p.j.own_built(7, &jo) && p.j.peer_built(7, &jp));
        const char* hr = start_check(ho, true, hp); const char* jr = start_check(jo, true, jp);
        CHECK(hr && jr && std::strncmp(hr, "Netplay off", 11) == 0 && std::strncmp(jr, "Netplay off", 11) == 0 && std::strcmp(hr, jr) != 0);
        // and a lost report: the 1 vs 1 PC refuses ("did not confirm"), the 2 vs 2 PC would start; its Cancel ends the match there too
        CHECK(start_check(ONE, false, TWO) && !start_check(TWO, false, TWO));
    }
    {   // the give-up timer
        BlockTimer bt;
        CHECK(!bt.step(true, 0) && !bt.step(true, kGiveUpMs - 1) && bt.step(true, kGiveUpMs) && !bt.step(false, kGiveUpMs + 1) && !bt.step(true, kGiveUpMs + 2));
    }
}

// Wire refusal checks for the agreement messages over a lossy, reordering, duplicating link. The invariant: whenever the host may start
// (no block), both PCs would build the same mode.
static void test_agreement_random()
{
    for (int seed = 1; seed <= 300; seed++) {
        std::mt19937 r((unsigned)seed);
        const bool hon = r() % 5 != 0, jon = r() % 5 != 0;
        const Mode want = r() % 4 ? ONE : TWO;
        Pair p; p.open(0x9000u + (uint32_t)seed, hon, jon, want, 0);
        struct Fly { uint64_t at; bool to_j; uint8_t b[kMsgLen]; };
        std::vector<Fly> fly;
        const int loss = (int)(r() % 60);
        int starts = 0, mismatches = 0;
        bool changed = false;
        for (uint64_t t = 0; t < 30000; t += 10) {
            if (!changed && t > 8000 && r() % 400 == 0) { p.h.set_choice(p.h.choice() == ONE ? TWO : ONE); changed = true; }
            for (int side = 0; side < 2; side++) {
                Msg m;
                ModeLink& from = side ? p.j : p.h;
                if (from.take(t, &m))
                    for (int copy = 0; copy < (r() % 8 == 0 ? 2 : 1); copy++) {
                        if ((int)(r() % 100) < loss) continue;
                        Fly f; f.at = t + 5 + r() % 400; f.to_j = side == 0; encode(m, f.b); fly.push_back(f);
                    }
            }
            for (size_t i = 0; i < fly.size();) {
                if (fly[i].at <= t) { (fly[i].to_j ? p.j : p.h).receive_bytes(fly[i].b, kMsgLen, t); fly[i] = fly.back(); fly.pop_back(); }
                else i++;
            }
            if (!p.h.block_start(t)) { starts++; if (p.h.applied(t) != p.j.applied(t)) mismatches++; }
        }
        CHECK(mismatches == 0);
        if (loss < 50) CHECK(starts > 0);
    }
}

// ---- the whole fight: host start, start-to-build delays, closes on one side only, late opens, the give-up, the latch, the reports ----
// Two PCs, each with its own ModeLink, FightLatch, match counter and the give-up timer, a lossy link with delays,
// and the glue's rules: the host's gate (block_start, plus the planning block while a 1 vs 1 link is planned but not open; a
// Cross within 10 s of a Circle passes the open link's own wait, never the cooldown or the planning block), the 15 s give-up (the link closes,
// the room plays 2 vs 2), a link that opens on the joiner up to 300 ms after the host (the plan's trip), closes on one side only (the other side
// notices after up to 60 s, as the glue's bad-match count can take), and a fight: the host's Cross latches, the joiner's last room frame
// comes one trip later (1 fight in 20: 0.3-5 s later, an unmeasured margin), each builder runs 0..4 s after that, labelled with that
// PC's own match number. the session starts 0.5-6 s after both builds and only once both PCs armed the match, which each
// does 300-500 ms after the last match ended (or was refused); the next Cross can come 50 ms after the end (the pick's quick READY), so a build
// can come before its PC's arm. Nothing is sent while a netplay match runs. Asserted for every fight: both PCs built the same
// mode, or (both on one netplay link at the session start) the start check refuses on both PCs (each runs it with its own reports); a refusal
// with the same build on both PCs ("did not confirm") must not happen on a loss-free link.
struct SimOut { int silent_open = 0, fights = 0, ones = 0, refused = 0, refused_both = 0, false_ref = 0, false_ref_clean = 0, silent_bad = 0, silent_exempt = 0, silent_late = 0, netplay_bad = 0, giveups = 0, exempt = 0, early = 0; };
static SimOut fight_sim(bool latch, bool relabel)
{
    SimOut o;
    for (int seed = 1; seed <= 400; seed++) {
        std::mt19937 r((unsigned)(seed * 7919));
        const bool clean = seed % 4 == 0;
        const int loss = clean ? 0 : (int)(r() % 40);
        const Mode offer_setting = r() % 5 ? ONE : TWO;
        ModeLink H, J; FightLatch HL, JL; BlockTimer HB;
        uint32_t sess = 0, next_sess = 0x100u * (uint32_t)seed;
        // link state per side: 0 none, 1 planning (host only: opened, not met yet), 2 open
        int hs = 0, js = 0; uint64_t j_open_at = 0, j_close_at = 0, h_close_at = 0, plan_at = 0;
        bool given_up = false;
        uint32_t hk = 0, jk = 0; uint64_t h_arm = 0, j_arm = 0;   // each PC's match counter and its pending arm
        Mode h_last = TWO, j_last = TWO;                          // each PC's last build (the glue's fallback for `own`)
        struct Fly { uint64_t at; bool to_j; bool report; uint8_t b[kReportLen]; };
        std::vector<Fly> fly;
        // the fight: 0 none (room), 1 building / waiting for the start, 2 a netplay match running
        int phase = 0; uint64_t j_frame_at = 0, h_build_at = 0, j_build_at = 0, start_at = 0, end_at = 0, delay = 0;
        Mode hb = TWO, jb = TWO; bool hb_done = false, jb_done = false, exempt = false;
        uint64_t cross_t = 0;
        uint64_t next_cross = 2000 + r() % 3000, circle = 0; bool circled = false, quick = false;
        for (uint64_t t = 0; t < 150000; t += 10) {
            // the native link: the host plans as soon as it has none (native_poll); the two meet only once the joiner has none either
            if (hs == 0 && phase == 0) { hs = 1; plan_at = t + 200 + r() % 800; }
            if (hs == 1 && js == 0 && t >= plan_at) {
                sess = ++next_sess; H.open(sess, true, true, t); H.set_choice(given_up ? TWO : offer_setting); hs = 2; hk = 0; h_arm = 0;
                j_open_at = t + r() % 300;
            }
            if (hs == 2 && js == 0 && j_open_at && t >= j_open_at) { J.open(sess, false, true, t); js = 2; j_open_at = 0; jk = 0; j_arm = 0; }
            // random closes on one side only (never in a running match); the other side notices later
            if (phase != 2 && hs == 2 && js == 2 && !h_close_at && !j_close_at && r() % 3000 == 0) {
                if (r() % 2) { H.close(t); hs = 0; j_close_at = t + 500 + r() % 60000; }   // the joiner's link lingers
                else { J.close(t); js = 0; h_close_at = t + 500 + r() % 60000; }            // the host's link lingers
            }
            if (j_close_at && t >= j_close_at) { if (js == 2) J.close(t); js = 0; j_close_at = 0; }
            if (h_close_at && t >= h_close_at) { if (hs == 2) H.close(t); hs = 0; h_close_at = 0; }
            // each PC arms its next match 300-500 ms after the last one ended (match_arm: the relabel of a build no start has used)
            if (h_arm && t >= h_arm) { h_arm = 0; hk++; if (relabel) H.relabel(hk, t); }
            if (j_arm && t >= j_arm) { j_arm = 0; jk++; if (relabel) J.relabel(jk, t); }
            // messages (none while a netplay match runs)
            auto send = [&](ModeLink& from, bool to_j) {
                Msg m; if (from.take(t, &m) && (int)(r() % 100) >= loss) { Fly f; f.at = t + 10 + r() % 300; f.to_j = to_j; f.report = false; encode(m, f.b); fly.push_back(f); }
                Report rp; if (from.take_report(t, &rp) && (int)(r() % 100) >= loss) { Fly f; f.at = t + 10 + r() % 300; f.to_j = to_j; f.report = true; encode_report(rp, f.b); fly.push_back(f); }
            };
            if (phase != 2) { if (hs == 2) send(H, true); if (js == 2) send(J, false); }
            for (size_t i = 0; i < fly.size();) {
                if (fly[i].at > t) { i++; continue; }
                ModeLink& to = fly[i].to_j ? J : H;
                const bool up = fly[i].to_j ? js == 2 : hs == 2;
                if (up) { if (fly[i].report) to.receive_report_bytes(fly[i].b, kReportLen); else to.receive_bytes(fly[i].b, kMsgLen, t); }
                fly[i] = fly.back(); fly.pop_back();
            }
            // the host's gate and give-up (glue: the planning block while its 1 vs 1 link is planned but not open)
            const bool plan_block = hs == 1 && !given_up && offer_setting == ONE;
            const bool hard = H.hard_block(t) || plan_block, own_wait = H.link_block(t);
            if (phase == 0 && HB.step(own_wait || plan_block, t)) {   // the glue closes the link and gives 1 vs 1 up for the room
                given_up = true; o.giveups++;
                if (hs == 2) { H.close(t); j_close_at = t + 500 + r() % 2000; }
                hs = 0;
            }
            // room frames (the latch) while no fight is on its way; the joiner's go on until the start reaches it
            if (phase == 0) { HL.room(H.applied(t), t); JL.room(J.applied(t), t); }
            if (phase == 1 && t < j_frame_at) JL.room(J.applied(t), t);
            // the host presses Cross now and then (the room page); 1 press in 5 comes within 3 s of a Circle (back out of Battle settings)
            if (phase == 0 && t >= next_cross) {
                next_cross = t + (quick ? 100 : 500 + r() % 4000);
                if (r() % 5 == 0) { circle = t - r() % 3000; circled = true; }
                const bool circle_ok = circled && t - circle < 10000;
                if (!hard && (!own_wait || circle_ok)) {
                    exempt = own_wait; if (exempt) o.exempt++;
                    cross_t = t;
                    HL.cross(H.applied(t), t);
                    phase = 1;
                    delay = r() % 20 ? 20 + r() % 300 : 320 + r() % 4680;
                    j_frame_at = t + delay;   // the start reaches the joiner: its last room frame
                    h_build_at = t + r() % (quick ? 300 : 4000); j_build_at = j_frame_at + r() % (quick ? 300 : 4000); hb_done = jb_done = false; start_at = 0;
                    if (h_arm || j_arm) o.early++;
                    quick = false;
                }
            }
            if (phase == 1 && !hb_done && t >= h_build_at) { hb = latch ? HL.take(true, H.applied(t)) : H.applied(t); hb_done = true; h_last = hb; if (H.is_open()) H.set_built(hk, hb, t); }
            if (phase == 1 && !jb_done && t >= j_build_at) { jb = latch ? JL.take(false, J.applied(t)) : J.applied(t); jb_done = true; j_last = jb; if (J.is_open()) J.set_built(jk, jb, t); }
            if (phase == 1 && hb_done && jb_done && !start_at) start_at = std::max(h_build_at, j_build_at) + 500 + r() % 5500;
            // the session start: a netplay session needs both on one open link with the same match armed (the handshake's session id)
            if (phase == 1 && start_at && t >= start_at && (h_arm || j_arm)) start_at = std::max(h_arm, j_arm) + 600 + r() % 400;   // the handshake waits for both arms
            else if (phase == 1 && start_at && t >= start_at) {
                o.fights++; if (hb == ONE) o.ones++;
                const bool netplay = hs == 2 && js == 2 && hk == jk;
                bool refused = false;
                if (netplay) {
                    Mode own = h_last, pm = TWO, x; if (H.own_built(hk, &x)) own = x;
                    const bool hp = H.peer_built(hk, &pm); const char* hr = start_check(own, hp, pm);
                    own = j_last; if (J.own_built(jk, &x)) own = x;
                    const bool jp = J.peer_built(jk, &pm); const char* jr = start_check(own, jp, pm);
                    H.mark_started(); J.mark_started();
                    refused = hr || jr;
                    if (refused) { o.refused++; if (hr && jr) o.refused_both++; if (hb == jb) { o.false_ref++; if (clean) o.false_ref_clean++; } }
                    else if (hb != jb) o.netplay_bad++;
                } else if (hb != jb) {
                    o.silent_bad++;
                    if (exempt) o.silent_exempt++;
                    else if (delay > kHoldMs - kFreshMs - 600) o.silent_late++;
                    if (hs == 2 && js == 2) o.silent_open++;
                    if (std::getenv("SIM_DEBUG")) std::printf("    silent: seed %d t %llu hb %d jb %d hs %d js %d cross %llu delay %llu hbuild %llu jbuild %llu hclose_at %llu jclose_at %llu given %d\n", seed, (unsigned long long)t, (int)hb, (int)jb, hs, js,
                        (unsigned long long)cross_t, (unsigned long long)delay, (unsigned long long)h_build_at, (unsigned long long)j_build_at, (unsigned long long)h_close_at, (unsigned long long)j_close_at, (int)given_up);
                }
                if (netplay && !refused) { phase = 2; end_at = t + 3000 + r() % 5000; }
                else {
                    phase = 0; next_cross = t + 1000 + r() % 3000;
                    if (netplay) { h_arm = t + 300 + r() % 200; j_arm = t + 300 + r() % 200; }   // the Cancel ends the match on both; each arms the next
                }
            }
            if (phase == 2 && t >= end_at) {
                phase = 0; quick = r() % 2 == 0; next_cross = t + 50 + r() % (quick ? 200 : 3000);   // the pick's quick READY: the next Cross can come before this PC's arm
                if (hs == 2) h_arm = t + 300 + r() % 200;
                if (js == 2) j_arm = t + 300 + r() % 200;
            }
        }
    }
    std::printf("  fight sim (%s%s): %d fights (%d 1v1), %d refused (%d on both PCs' own checks, %d with the same build, %d of them on a loss-free link), %d give-ups, "
                "%d exempt starts, %d builds before an arm; %d silent mismatches (%d through the Circle exemption, %d with the joiner's last frame over %llu ms late), %d netplay mismatches\n",
                latch ? "latched" : "NO latch", relabel ? "" : ", NO relabel", o.fights, o.ones, o.refused, o.refused_both, o.false_ref, o.false_ref_clean, o.giveups, o.exempt, o.early,
                o.silent_bad, o.silent_exempt, o.silent_late, (unsigned long long)(kHoldMs - kFreshMs - 600), o.netplay_bad);
    return o;
}
static void test_fight_sim()
{
    const SimOut a = fight_sim(true, true);
    CHECK(a.netplay_bad == 0);                        // the required start check catches every mismatch a netplay session would see
    // No silent mismatch with both links open at the session start, and none at all but two known residuals, both with a link that closed
    // (on one PC or both) between the host's Cross and the session start, so no session could check that fight: a Cross let through the open
    // link's own wait by the 10 s Circle exemption (the Leave-room box; it stays there until the M0 map shows whether
    // the start gate's page stops under that box: such a start is refused on both PCs while both links stay open), and a joiner whose last room frame
    // came more than 2.4 s after the host's Cross. The sim closes a link every ~30 s.
    CHECK(a.silent_open == 0 && a.silent_bad == a.silent_exempt + a.silent_late);
    CHECK(a.silent_exempt * 10 < a.exempt);            // a residual of the exemption, not its rule
    CHECK(a.fights > 1000 && a.ones > 300 && a.early > 50);
    CHECK(a.refused > 0 && a.refused_both > 0);        // the refusal path: real mismatches, refused by both PCs' own checks
    CHECK(a.false_ref_clean == 0);                     // a build before its arm is not refused on a loss-free link
    // The control without the latch (the builder reads the live mode): with the link rules (a fresh ack means a fresh hold, an open
    // link never uses an older link's keep) it shows no other silent kind in this sim either; printed for comparison, the latch stays (the
    // build is the mode the start was let through with).
    const SimOut b = fight_sim(false, true);
    CHECK(b.netplay_bad == 0 && b.silent_open == 0);
    const SimOut c = fight_sim(true, false);
    CHECK(c.netplay_bad == 0 && c.false_ref_clean > 0);   // the control: without the relabel, a quick READY's build is refused on both PCs
}

// ---- 3. the room write and the predicted fighter map ----
// (the earlier project's world write that dropped the partners after the build, and its model of the builder, are not part of this port)
struct Rec { uint16_t member; uint8_t team; bool com; uint16_t fighter; };
static void room_image(uint8_t img[PickRule::kRoomSize], const Rec rec[4], uint32_t sup0 = 0x0C9, uint32_t sup1 = 0x0D0)
{
    std::memset(img, 0, PickRule::kRoomSize);
    for (int i = 0; i < 4; i++) {
        uint8_t* q = img + PickRule::kOffRecords + PickRule::kRecSize * (uint32_t)i;
        PickRule::put_be16(q + PickRule::kRecMember, rec[i].member);
        PickRule::put_be16(q + PickRule::kRecFighter, rec[i].fighter);
        q[PickRule::kRecTeam] = rec[i].team;
        q[PickRule::kRecCom] = rec[i].com ? 1 : 0;
        q[0x17] = (uint8_t)(0x40 + i);   // a field the writes never touch
        PickRule::put_be16(q + PickRule::kRecSupport, (uint16_t)(rec[i].team == 1 ? sup1 : sup0));
        img[PickRule::kOffSlotTeam + i] = rec[i].team <= 1 ? rec[i].team : 2;
    }
    PickRule::put_be32(img + PickRule::kOffTeamSupport0, sup0); PickRule::put_be32(img + PickRule::kOffTeamSupport1, sup1);
}
static uint8_t rec_team(const uint8_t* img, int i) { return img[PickRule::kOffRecords + PickRule::kRecSize * (uint32_t)i + PickRule::kRecTeam]; }

static void one_case(const char* name, const Rec rec[4], Prep want, int moved_want = -1)
{
    uint8_t img[PickRule::kRoomSize], before[PickRule::kRoomSize];
    room_image(img, rec); std::memcpy(before, img, sizeof img);
    PrepInfo pi;
    const Prep p = prepare_room(img, &pi);
    if (p != want) { std::printf("  case %s: prepare %s\n", name, prep_text(p)); }
    CHECK(p == want);
    if (p != Prep::Ok) { CHECK(!std::memcmp(img, before, sizeof img)); return; }
    if (moved_want >= 0) CHECK(pi.moved == moved_want);
    // only team bytes, slot team bytes and the moved records' supports changed
    for (uint32_t i = 0; i < PickRule::kRoomSize; i++) {
        if (img[i] == before[i]) continue;
        const bool rec_field = i >= PickRule::kOffRecords && i < PickRule::kOffRecords + 4 * PickRule::kRecSize &&
                               ((i - PickRule::kOffRecords) % PickRule::kRecSize == PickRule::kRecTeam || (i - PickRule::kOffRecords) % PickRule::kRecSize == PickRule::kRecSupport ||
                                (i - PickRule::kOffRecords) % PickRule::kRecSize == PickRule::kRecSupport + 1);
        CHECK(rec_field || (i >= PickRule::kOffSlotTeam && i < PickRule::kOffSlotTeam + 4));
    }
    // one human a team, each before its COM
    CHECK(rec_team(img, pi.human[0]) != rec_team(img, pi.human[1]) && rec_team(img, pi.human[0]) <= 1 && rec_team(img, pi.human[1]) <= 1);
    for (int k = 0; k < 2; k++) CHECK(rec_team(img, pi.com_with[k]) == rec_team(img, pi.human[k]) && pi.human[k] < pi.com_with[k]);
    { uint8_t again[PickRule::kRoomSize]; std::memcpy(again, img, sizeof img); PrepInfo p2; CHECK(prepare_room(again, &p2) == Prep::Ok && p2.moved == 0 && !std::memcmp(again, img, sizeof img)); }
    // the predicted map of the room: every pad on its own fighter
    const Ownership::Map m = Ownership::predict_map(img, Ownership::plan_seats(2));
    // the pad ownership: the 2 humans are records 0 and 1 in every case here (host member 1 = slot 0, joiner member 2 = slot 1)
    CHECK(m.err == FighterMap::MAP_OK && Ownership::own_ok(m, 0) && Ownership::own_ok(m, 1));
}

static void test_room_world()
{
    // members 1 (host, record 0) and 2 (joiner, record 1)
    { const Rec r[4] = { { 1, 0, false, 5 }, { 2, 1, false, 6 }, { 0, 0, true, 7 }, { 0, 1, true, 8 } }; one_case("versus already", r, Prep::Ok, 0); }
    { const Rec r[4] = { { 1, 1, false, 5 }, { 2, 1, false, 6 }, { 0, 0, true, 7 }, { 0, 0, true, 8 } }; one_case("humans together on blue", r, Prep::Ok, 2); }
    { const Rec r[4] = { { 1, 0, false, 5 }, { 2, 0, false, 6 }, { 0, 1, true, 7 }, { 0, 1, true, 8 } }; one_case("humans together on red", r, Prep::Ok, 2); }
    { const Rec r[4] = { { 1, 2, false, 5 }, { 2, 2, false, 6 }, { 0, 2, true, 7 }, { 0, 2, true, 8 } }; one_case("teams unset", r, Prep::Ok, 4); }
    { const Rec r[4] = { { 1, 1, false, 5 }, { 2, 0, false, 6 }, { 0, 0, true, 7 }, { 0, 1, true, 8 } }; one_case("versus, COMs crossed", r, Prep::Ok, 0); }
    { const Rec r[4] = { { 2, 0, false, 5 }, { 1, 0, false, 6 }, { 0, 1, true, 7 }, { 0, 1, true, 8 } }; one_case("member ids reversed", r, Prep::Ok, 2); }
    // refusals: nothing written
    { const Rec r[4] = { { 0, 0, true, 7 }, { 0, 1, true, 8 }, { 1, 0, false, 5 }, { 2, 1, false, 6 } }; one_case("COMs first", r, Prep::NoOrder); }
    { const Rec r[4] = { { 1, 0, false, 5 }, { 2, 1, false, 6 }, { 3, 0, false, 7 }, { 0, 1, true, 8 } }; one_case("3 humans", r, Prep::NotTwoHumans); }
    { const Rec r[4] = { { 1, 0, false, 5 }, { 0, 1, true, 6 }, { 0, 0, true, 7 }, { 0, 1, true, 8 } }; one_case("1 human", r, Prep::NotTwoHumans); }
    { const Rec r[4] = { { 1, 0, false, 5 }, { 1, 1, false, 6 }, { 0, 0, true, 7 }, { 0, 1, true, 8 } }; one_case("same member twice", r, Prep::NotTwoHumans); }
    { const Rec r[4] = { { 1, 0, false, 5 }, { 0, 1, false, 6 }, { 0, 0, true, 7 }, { 0, 1, true, 8 } }; one_case("member 0 not a COM", r, Prep::NotTwoHumans); }
    {   // a human between the COMs: one way still works (record 0 human, 1 COM, 2 human, 3 COM)
        const Rec r[4] = { { 1, 0, false, 5 }, { 0, 0, true, 7 }, { 2, 1, false, 6 }, { 0, 1, true, 8 } };
        uint8_t img[PickRule::kRoomSize]; room_image(img, r); PrepInfo pi;
        CHECK(prepare_room(img, &pi) == Prep::Ok && pi.moved == 0 && pi.com_with[0] == 1 && pi.com_with[1] == 3);
        // a 2-player plan's seats are records 0 and 1: the session start refuses this room (a human outside the seats), as it does in 2 vs 2
        CHECK(Ownership::predict_map(img, Ownership::plan_seats(2)).err == FighterMap::MAP_EXTRA);
    }
    {   // the moved record takes its new team's support
        const Rec r[4] = { { 1, 1, false, 5 }, { 2, 1, false, 6 }, { 0, 0, true, 7 }, { 0, 0, true, 8 } };
        uint8_t img[PickRule::kRoomSize]; room_image(img, r, 0x0C9, 0x0D0); PrepInfo pi;
        CHECK(prepare_room(img, &pi) == Prep::Ok);
        for (int i = 0; i < 4; i++) {
            const uint8_t* q = img + PickRule::kOffRecords + PickRule::kRecSize * (uint32_t)i;
            CHECK(PickRule::be16(q + PickRule::kRecSupport) == (q[PickRule::kRecTeam] ? 0x0D0 : 0x0C9));
            CHECK(img[PickRule::kOffSlotTeam + i] == q[PickRule::kRecTeam]);
        }
    }
}

// ---- the start gate's scope and pre-plan block; a human host's Cross at any moment after the joiner arrives ----
static void test_field_gate()
{
    CHECK(block_kind(false, true, true, true, true) == 0);                       // not in a room: never (the room scene runs on the Friendly menu)
    CHECK(block_kind(true, false, false, false, false) == 0);
    CHECK(block_kind(true, false, false, false, true) == 1);
    CHECK(block_kind(true, true, false, false, true) == 2 && block_kind(true, false, true, false, false) == 2 && block_kind(true, false, false, true, false) == 2);
    PreOpen po; po.in_room = true; po.owner = true; po.want = 2; po.offer = ONE;
    CHECK(pre_block(po));
    { PreOpen q = po; q.offer = TWO; CHECK(!pre_block(q)); }
    { PreOpen q = po; q.owner = false; CHECK(!pre_block(q)); }                  // a joiner never holds its start
    { PreOpen q = po; q.link_open = true; CHECK(!pre_block(q)); }               // the open link's own blocks take over
    { PreOpen q = po; q.want = 3; CHECK(!pre_block(q)); }                        // 3-4 players: no 1 vs 1
    { PreOpen q = po; q.want = 0; CHECK(!pre_block(q)); }
    { PreOpen q = po; q.in_room = false; CHECK(!pre_block(q)); }
    { PreOpen q = po; q.link_allowed = false; CHECK(!pre_block(q)); }           // ranked room, netplay off: no link will come
    { PreOpen q = po; q.given_up = true; CHECK(!pre_block(q)); }
    { PreOpen q = po; q.one_given_up = true; CHECK(!pre_block(q)); }            // this room plays 2 vs 2
    { PreOpen q = po; q.phase_off = false; CHECK(!pre_block(q)); }

    // the gate's decision on one pad read (OneVsOne::StartGate) and the give-up's clock (OneVsOne::WaitWatch)
    {
        CHECK(fresh(100, 100, 500) && fresh(150, 100, 500) && !fresh(0, 100, 500) && fresh(1, 400, 500) && !fresh(1, 600, 500));   // a newer clock is fresh: no underflow
        const uint16_t X = kPadCross, O = kPadCircle;
        StartGate g; StartGate::Out o;
        o = g.step(X, 1000, false, 2, 1000, 0, 0); CHECK(o.held && o.held_new && !(o.b & X));                 // a start attempt in a hard block
        o = g.step(X, 1016, false, 2, 1016, 0, 0); CHECK(o.held && !o.held_new);                             // still the same press
        o = g.step(0, 1032, false, 2, 1032, 0, 0); CHECK(!o.held);
        o = g.step(X, 1048, false, 2, 1048, 0, 1040); CHECK(!o.held && (o.b & X) && o.box && o.passed_edge); // the Battle settings page: passes
        o = g.step(0, 1064, false, 2, 1064, 0, 1060);
        o = g.step(O, 1080, false, 2, 1080, 0, 1070); o = g.step(0, 1096, false, 2, 1096, 0, 1070);           // its Back (Circle there): arms nothing
        o = g.step(X, 2000, false, 2, 2000, 0, 1070); CHECK(o.held && o.held_new);
        o = g.step(0, 2016, false, 2, 2016, 0, 0);
        o = g.step(O, 3000, false, 2, 3000, 0, 0); o = g.step(0, 3016, false, 2, 3016, 0, 0);                 // Circle on the room page: the Leave box
        o = g.step(X, 3400, false, 2, 3400, 0, 0); CHECK(!o.held && (o.b & X) && o.box && o.passed_edge);    // its Yes passes in a hard block too
        o = g.step(X, 3416, false, 2, 3416, 0, 0); CHECK(!o.held && (o.b & X));                               // the whole press
        o = g.step(0, 3432, false, 2, 3432, 0, 0);
        o = g.step(X, 3600, false, 2, 3600, 0, 0); CHECK(o.held);                                             // kind 2: one press a Circle
        o = g.step(0, 3616, false, 2, 3616, 0, 0);
        o = g.step(O, 4000, false, 1, 4000, 0, 0); o = g.step(0, 4016, false, 1, 4016, 0, 0);
        o = g.step(X, 4100, false, 1, 4100, 0, 0); CHECK(!o.held); o = g.step(0, 4116, false, 1, 4116, 0, 0);
        o = g.step(X, 4200, false, 1, 4200, 0, 0); CHECK(!o.held); o = g.step(0, 4216, false, 1, 4216, 0, 0);   // kind 1: the 10 s window, as before
        o = g.step(X, 14100, false, 1, 14100, 0, 0); CHECK(o.held); o = g.step(0, 14116, false, 1, 14116, 0, 0);
        o = g.step(X, 15000, false, 0, 15000, 0, 0); CHECK(!o.held && o.passed_edge && !o.box);               // no block: the start passes
        o = g.step(0, 15016, false, 0, 15016, 0, 0);
        o = g.step(X, 16000, false, 2, 15000, 0, 0); CHECK(!o.held); o = g.step(0, 16016, false, 2, 15000, 0, 0);   // not on the room page
        o = g.step(X, 17000, false, 2, 17000, 16500, 0); CHECK(!o.held); o = g.step(0, 17016, false, 2, 17016, 16500, 0);   // a fight on screen
        o = g.step(X, 18000, false, 2, 18010, 0, 0); CHECK(o.held);                                           // a newer page clock counts
        o = g.step(X, 18016, true, 2, 18016, 0, 0); CHECK(!o.held && (o.b & X));                              // a running netplay match: never
        // the give-up: from a real start attempt only, its clock kept across a one-tick drop
        WaitWatch w; bool rec = false;
        CHECK(!w.step(true, 0, 0, 0, &rec) && !rec);
        CHECK(!w.step(true, 100, 1, 100, &rec) && rec);                                    // one held press: the notice, no give-up yet
        bool gave = false;
        for (uint64_t t = 200; t <= 40000; t += 100) gave = gave || w.step(true, 100, 1, t);
        CHECK(!gave);                                                                      // one stray Cross never ends 1 vs 1 for the room
        WaitWatch w2; uint64_t gave_at = 0;
        for (uint64_t t = 0; t <= 30000 && !gave_at; t += 100) {
            const uint32_t n = t >= 800 ? 2 : t >= 100 ? 1 : 0;
            const bool wait = t != 4000;                                                   // the pre-plan to planning hand-off: one tick
            if (w2.step(wait, n >= 2 ? 800 : n ? 100 : 0, n, t)) gave_at = t;
        }
        CHECK(gave_at == 15100);                                                           // 15 s from the first held press, the gap kept the clock
        WaitWatch w3; uint64_t g3 = 0;
        for (uint64_t t = 0; t <= 40000 && !g3; t += 100) {
            const uint32_t n = t >= 3000 ? 6 : t >= 2700 ? 5 : t >= 1600 ? 4 : t >= 100 ? 1 : 0;
            const bool wait = t < 1000 || t >= 2500;                                       // a real end of the wait (1.5 s): the clock starts again
            if (w3.step(wait, t >= 3000 ? 3000 : t >= 2700 ? 2700 : t >= 1600 ? 1600 : 100, n, t)) g3 = t;
        }
        CHECK(g3 == 17700);                                                                // from the new wait's first held press (2.7 s), not the old one's
    }

    // The field race through the glue's pieces: the joiner enters at 0; native_poll's 100 ms tick runs one_poll (OneVsOne::WaitWatch, the give-up),
    // then the pre-plan block (OneVsOne::pre_block), then the link's open at `to` (the plan block) and its plan at `tp` (public server: 1-8 s); messages
    // take 20-200 ms one way with 10% loss; the pad is read every 16 ms through OneVsOne::StartGate. The host presses Cross (100 ms) at tc and again
    // every 700 ms until a press reaches the game. The fight's mode on each PC: the host's at its passing Cross, the joiner's at its last room frame.
    // Scenarios (it % 6): 0 plain; 1 the host first works on Battle settings (3 Crosses there, then its Back); 2 the first rendezvous fails and is
    // tried again 5 s later (the one-tick drop of the wait); 3 the host leaves the room (Circle, then the Leave box's Cross) while the link is still
    // planning; 4 the joiner's answers never arrive (the give-up with a link, then the cooldown); 5 no link is ever planned (the pre-plan give-up).
    std::mt19937 rng(14);
    int old_bad = 0, old_n = 0, new_bad = 0, runs = 0, sc_n[6] = {}, sc_one[6] = {}, sc_gave[6] = {}, left_ok = 0, box_counted = 0;
    const uint64_t kNever = ~0ull >> 1;
    for (int it = 0; it < 4000; it++) {
        const int sc = it % 6;
        const uint64_t to = sc == 5 ? kNever : 500 + rng() % 1000, tp0 = to == kNever ? kNever : to + 1000 + rng() % 7000;
        const uint64_t d = 20 + rng() % 180, lastf = 300 + rng() % 1200, ts = rng() % 4000, sdur = 1500 + rng() % 1500, tretry = 1000 + rng() % 2000;
        const uint64_t tc = sc == 1 ? ts + sdur + 200 + rng() % 4000 : rng() % 12000;
        const uint64_t tl = sc == 3 ? 200 + rng() % (tp0 - 700) : 0, tlx = tl + 300 + rng() % 500;
        for (int gate = sc == 0 ? 0 : 1; gate < 2; gate++) {
            ModeLink H, J; bool hopen = false, jopen = false, link = false, plan = false, pre = false, one_gu = false, failed_once = false, gave = false;
            uint64_t tp = tp0, retry_at = 0, held_ms = 0, settings_ms = 0; uint32_t presses = 0;
            StartGate sg; WaitWatch ww;
            std::deque<std::pair<uint64_t, Msg>> toj, toh;
            std::mt19937 loss(it * 2 + gate);
            uint64_t pass = 0; bool left = false, left_fast = false;
            uint64_t next_press = tc;
            for (uint64_t t = 0; t < 60000 && !pass && !left; t += 4) {
                Msg m;
                if (hopen && H.take(t, &m) && loss() % 10) toj.push_back({ t + d, m });
                if (jopen && J.take(t, &m) && loss() % 10 && sc != 4) toh.push_back({ t + d, m });
                while (!toj.empty() && toj.front().first <= t) { if (jopen) J.receive(toj.front().second, t); toj.pop_front(); }
                while (!toh.empty() && toh.front().first <= t) { if (hopen) H.receive(toh.front().second, t); toh.pop_front(); }
                if (t % 100 == 0) {   // native_poll
                    const bool wait = (hopen && H.link_block(t)) || plan || pre;
                    if (gate && ww.step(wait, held_ms, presses, t)) {
                        gave = true;
                        if (link) { H.close(t); J.close(t); hopen = jopen = false; link = plan = false; toj.clear(); toh.clear(); }
                        else pre = false;
                        one_gu = true;
                    }
                    PreOpen po; po.link_open = link; po.in_room = true; po.owner = true; po.want = 2; po.one_given_up = one_gu; po.offer = ONE;
                    pre = pre_block(po);
                    if (!link && !one_gu && !failed_once && t >= to) { link = true; plan = true; }   // native_open: conn_open sets the plan block
                    if (retry_at && t >= retry_at) { retry_at = 0; if (!one_gu) { link = true; plan = true; tp = t + tretry; } }   // the glue's link retry
                    if (link && plan && t >= tp) {
                        if (sc == 2 && !failed_once) { failed_once = true; link = plan = false; retry_at = t + 5000; }   // the rendezvous failed
                        else { H.open(0x77, true, true, t); H.set_choice(ONE); J.open(0x77, false, true, t); hopen = jopen = true; plan = false; }
                    }
                }
                if (t % 16) continue;   // the pad read
                uint16_t b = 0;
                const bool on_settings = sc == 1 && t >= ts && t < ts + sdur;
                if (on_settings) {
                    settings_ms = t;
                    for (uint64_t k = 300; k <= 1100; k += 400) if (t >= ts + k && t < ts + k + 100) b |= kPadCross;
                    if (t >= ts + sdur - 64) b |= kPadCircle;   // its Back
                } else if (sc == 3) {
                    if (t >= tl && t < tl + 100) b |= kPadCircle;
                    if (t >= tlx && t < tlx + 100) b |= kPadCross;
                } else {
                    while (t >= next_press + 100) next_press += 700;
                    if (t >= next_press) b |= kPadCross;
                }
                if (gate == 0) {   // the old gate: its page never ran, every Cross passes
                    if (b & kPadCross) pass = t;
                    continue;
                }
                const int kind = block_kind(true, plan, pre, t < H.cool_until(), hopen && H.link_block(t));
                const uint32_t before = presses;
                const StartGate::Out o = sg.step(b, t, false, kind, t, 0, settings_ms);
                if (o.held) { held_ms = t; if (o.held_new) presses++; }
                if (on_settings && presses != before) box_counted++;
                if (!(o.b & kPadCross) || !o.passed_edge) continue;
                if (on_settings) continue;                       // a Battle settings Cross: never a start
                if (sc == 3) { left = true; left_fast = t < tlx + 16 && (o.box || kind == 0); continue; }
                pass = t;
            }
            if (gate == 0) {
                if (!pass) continue;
                old_n++;
                old_bad += (hopen ? H.applied(pass) : TWO) != ONE;   // a host start before the answer is not 1 vs 1 here
                continue;
            }
            if (left) { runs++; sc_n[sc]++; left_ok += left_fast && !gave; continue; }
            if (!pass) continue;
            const Mode hm = H.applied(pass);
            const uint64_t jt = pass + d + lastf;
            for (uint64_t t = pass; t <= jt; t += 10) {
                Msg m;
                if (hopen && H.take(t, &m)) toj.push_back({ t + d, m });
                while (!toj.empty() && toj.front().first <= t) { if (jopen) J.receive(toj.front().second, t); toj.pop_front(); }
                if (jopen) J.take(t, &m);
            }
            const Mode jm = J.applied(jt);
            new_bad += hm != jm;
            runs++; sc_n[sc]++; sc_one[sc] += hm == ONE && jm == ONE; sc_gave[sc] += gave;
        }
    }
    std::printf("  field race: old gate %d of %d plain starts not 1 vs 1; new gate %d runs, %d mismatches; 1 vs 1 by scenario %d/%d %d/%d %d/%d (gave %d), left %d/%d, gave %d/%d %d/%d\n",
                old_bad, old_n, runs, new_bad, sc_one[0], sc_n[0], sc_one[1], sc_n[1], sc_one[2], sc_n[2], sc_gave[2], left_ok, sc_n[3], sc_gave[4], sc_n[4], sc_gave[5], sc_n[5]);
    CHECK(runs == 4000);                           // every run ended in a start or a leave: no soft lock hides behind a skipped run
    CHECK(old_n > 0 && old_bad * 4 > old_n);       // the field symptom: many human starts came before the answer
    CHECK(new_bad == 0);                           // the new gate: the same mode on both PCs, in every scenario
    CHECK(sc_one[0] == sc_n[0] && sc_gave[0] == 0);
    CHECK(sc_one[1] == sc_n[1] && sc_gave[1] == 0 && box_counted == 0);   // Battle settings' Crosses pass, never count, and its Back arms no Leave pass
    CHECK(sc_one[2] + sc_gave[2] == sc_n[2] && sc_one[2] * 2 > sc_n[2]);   // a retry: 1 vs 1, or the give-up 15 s after the first press (not restarted)
    CHECK(left_ok == sc_n[3]);                     // the Leave box's Cross passes at once in the pre-plan and planning blocks
    CHECK(sc_gave[4] == sc_n[4] && sc_one[4] == 0 && sc_gave[5] == sc_n[5] && sc_one[5] == 0);   // no answer / no link: the give-up frees the start
}

int main()
{
    test_settings();
    test_wire();
    test_agreement_basic();
    test_agreement_random();
    test_fight_sim();
    test_room_world();
    test_field_gate();
    std::printf("rules_1v1_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
