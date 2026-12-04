// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// ranked_room_test.cpp -- host test of src/jstars/netplay/ranked_room.h, the ranked / friendly room rules: the switches and the detect
// mode, the scene targets and evidence bits, the room's kind, the policy per kind, the host's start decision with the Ack bits, the match
// end's cause, room leaves and the expected players, and that every room is paired as before while detection only logs. No game, no GPU.
#include "../ranked_room.h"
#include "../fighter_map.h"
#include <cstdio>
#include <initializer_list>
static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace JStars::Netplay;

// The battle builder's view of a room: team-0 records first, then team-1, each in record order; battle player index = team * 2 + its place
// in that team; a human's net slot = FighterMap::placement_net_slot; a COM has none (-1).
struct Fight { int32_t net[6]; uint16_t pm[6]; int me_of_rec[4]; };
static bool build(const uint8_t team[4], const uint8_t com[4], const uint16_t rm[4], Fight* f)
{
    for (int i = 0; i < 6; i++) { f->net[i] = -1; f->pm[i] = 0; }
    for (int r = 0; r < 4; r++) f->me_of_rec[r] = -1;
    int place[2] = {0, 0};
    for (int t = 0; t <= 1; t++)
        for (int r = 0; r < 4; r++) {
            if (team[r] != t) continue;
            if (place[t] >= 2) return false;
            const int bp = t * 2 + place[t]++;
            f->me_of_rec[r] = bp;
            if (!com[r]) { f->net[bp] = FighterMap::placement_net_slot(team, com, r); f->pm[bp] = rm[r]; }
        }
    return place[0] == 2 && place[1] == 2;
}

int main()
{
    using namespace JStars::Netplay::Ranked;
    // ---- switches ----
    CHECK(on_flag("1") && !on_flag("0") && !on_flag("") && !on_flag(nullptr) && !on_flag("11") && !on_flag("yes"));
    CHECK(off_flag("0") && !off_flag("1") && !off_flag(nullptr) && !off_flag(""));
    // JSTARS_NETPLAY_RANKED_DETECT: absent or anything else = log only (the default), 1 = act, 0 = no observer
    CHECK(detect_mode(nullptr) == Detect::Log && detect_mode("") == Detect::Log && detect_mode("2") == Detect::Log && detect_mode("yes") == Detect::Log);
    CHECK(detect_mode("1") == Detect::Act && detect_mode("0") == Detect::Off);
    // log only: whatever was detected, the rules see Unknown, so every room is paired exactly as before the ranked rules (also with JSTARS_NETPLAY_RANKED=1)
    for (Kind k : {Kind::Unknown, Kind::Friendly, Kind::Ranked})
        for (Detect d : {Detect::Off, Detect::Log}) {
            CHECK(effective(k, d) == Kind::Unknown);
            for (bool on : {false, true}) {
                const Policy p = policy(effective(k, d), on);
                CHECK(p.link && p.after_menu && p.rearm && !p.host_decides && !p.arm_at_sync && !p.refuse_scores);
            }
        }
    CHECK(effective(Kind::Ranked, Detect::Act) == Kind::Ranked && effective(Kind::Friendly, Detect::Act) == Kind::Friendly);

    // ---- the scene targets (to confirm with the M0 map) and the evidence bits ----
    // PS4: no built-in targets until the M0 map names them (the defaults are 0; the earlier defaults were the other console's ids), so the
    // evidence checks run on targets set here
    { Targets z; CHECK(z.ranked[0] == 0 && z.ranked[1] == 0 && z.friendly[0] == 0 && z.friendly[1] == 0); }
    { Targets t; CHECK(parse_targets("1A00,1B00;2A00,2B00", &t));
      CHECK(evidence_of(t, 0x2A00u) == kEvF0 && evidence_of(t, 0x2B00u) == kEvF1 && evidence_of(t, 0x1A00u) == kEvR0 && evidence_of(t, 0x1B00u) == kEvR1);
      CHECK(evidence_of(t, 0) == 0 && evidence_of(t, 0x2A04u) == 0);
      CHECK(ev_friendly(kEvF1) && !ev_friendly(kEvR0) && ev_ranked(kEvR1) && !ev_ranked(kEvF0)); }
    { Targets t; CHECK(parse_targets("3A95B8,3A8B70;392090,3915C8", &t) && t.ranked[1] == 0x3A8B70u && t.friendly[1] == 0x3915C8u); }
    {   // one target per side leaves the second 0, and a 0 target never matches (a NULL indirect call is not "the ranked scene")
        Targets t; CHECK(parse_targets("0x1000;0x2000", &t) && t.ranked[0] == 0x1000u && t.ranked[1] == 0 && t.friendly[0] == 0x2000u && t.friendly[1] == 0);
        CHECK(evidence_of(t, 0) == 0 && evidence_of(t, 0x1000u) == kEvR0 && evidence_of(t, 0x2000u) == kEvF0);
    }
    { Targets t; CHECK(!parse_targets("", &t) && !parse_targets(nullptr, &t) && !parse_targets("1000", &t) && !parse_targets("1000;", &t) && !parse_targets("1,2,3;4", &t)
                       && !parse_targets("x;y", &t) && !parse_targets("1;2;3", &t) && !parse_targets("0;5", &t) && !parse_targets("5;0", &t) && !parse_targets("5,0;6", &t)
                       && !parse_targets("5;5", &t) && !parse_targets("5,6;7,6", &t) && t.ranked[0] == 0); }   // refused: the defaults stay (0 on PS4)

    // ---- the room's kind ----
    CHECK(kind_now(10000, 0, 0) == Kind::Unknown);
    CHECK(kind_now(10000, 9500, 0) == Kind::Ranked);
    CHECK(kind_now(10000, 0, 9990) == Kind::Friendly);
    CHECK(kind_now(10000, 7000, 0) == Kind::Unknown);                  // stale (> kFreshMs)
    CHECK(kind_now(10000, 9999, 9000) == Kind::Friendly);              // both fresh: Friendly wins, however recent the ranked stamp
    CHECK(kind_now(10000, 12000, 0) == Kind::Ranked);                  // a stamp newer than `now` (read race) is fresh, not "from the future"
    CHECK(kind_now(10000, 0, 10001) == Kind::Friendly);
    {   // Friendly is final for the room's life
        RoomKind rk;
        CHECK(!rk.see(0, Kind::Ranked, kEvR0) && rk.kind == Kind::Unknown && rk.ev == 0);   // no room: nothing
        CHECK(rk.see(41, Kind::Friendly, kEvF0) && rk.kind == Kind::Friendly);
        CHECK(!rk.see(41, Kind::Ranked, kEvR1) && rk.kind == Kind::Friendly);              // a ranked stamp later in a Friendly room: still Friendly
        CHECK(rk.ev == (kEvF0 | kEvR1));                                                   // ... but both targets are in the evidence (the log)
        for (int i = 0; i < 100; i++) CHECK(!rk.see(41, i & 1 ? Kind::Ranked : Kind::Unknown) && rk.kind == Kind::Friendly);
        CHECK(!rk.see(42, Kind::Unknown) && rk.kind == Kind::Unknown && rk.ev == 0);       // another room starts unknown
        CHECK(rk.see(42, Kind::Ranked, kEvR0) && rk.kind == Kind::Ranked);                 // only the ranked scene: Ranked ...
        CHECK(!rk.see(42, Kind::Unknown) && rk.kind == Kind::Ranked);                      // ... the fight hides both scenes: the kind stays
        CHECK(rk.see(42, Kind::Friendly, kEvF0) && rk.kind == Kind::Friendly);             // ... the Friendly scene shows up: Friendly, for good
        CHECK(!rk.see(42, Kind::Ranked) && rk.kind == Kind::Friendly);
        CHECK(!rk.see(0, Kind::Unknown) && rk.kind == Kind::Unknown && rk.room == 0);
    }
    // a change of kind is logged only, never a close or a give-up, whichever way it goes
    for (Kind a : {Kind::Unknown, Kind::Friendly, Kind::Ranked})
        for (Kind b : {Kind::Unknown, Kind::Friendly, Kind::Ranked})
            CHECK(on_kind_change(a, b) == (a == b ? Reaction::None : Reaction::LogOnly));

    // ---- the rules (a link takes them at its open) ----
    for (bool on : {false, true}) for (Kind k : {Kind::Friendly, Kind::Unknown}) {   // Friendly / Unknown: exactly as before the ranked rules
        const Policy p = policy(k, on);
        CHECK(p.link && p.after_menu && p.rearm && !p.host_decides && !p.arm_at_sync && !p.refuse_scores);
    }
    { const Policy p = policy(Kind::Ranked, false); CHECK(!p.link && !p.after_menu && !p.rearm && !p.refuse_scores); }   // DETECT=1, RANKED=0: no link
    { const Policy p = policy(Kind::Ranked, true); CHECK(p.link && !p.after_menu && !p.rearm && p.host_decides && p.arm_at_sync && p.refuse_scores); }
    { const Policy p = policy(Kind::Ranked, true, false); CHECK(p.link && p.host_decides && !p.refuse_scores); }      // JSTARS_NETPLAY_SCORE_GATE=0

    // ---- score uploads are refused only on a ranked link, only while its session runs; a Friendly session never refuses ----
    for (bool running : {false, true}) {
        CHECK(!refuse_uploads(Policy(), running));
        for (bool on : {false, true}) for (Kind k : {Kind::Friendly, Kind::Unknown}) for (Detect d : {Detect::Off, Detect::Log, Detect::Act})
            CHECK(!refuse_uploads(policy(effective(k, d), on), running));
        for (Detect d : {Detect::Off, Detect::Log}) CHECK(!refuse_uploads(policy(effective(Kind::Ranked, d), true), running));   // log only: never
        CHECK(refuse_uploads(policy(Kind::Ranked, true), running) == running);
        CHECK(!refuse_uploads(policy(Kind::Ranked, true, false), running));
    }

    // ---- the host decides go / cancel once, for every PC ----
    {
        const uint8_t kDrawn = 1;   // the Ack's fight-drawn bit (the glue's handshake carries it)
        const Policy rk = policy(Kind::Ranked, true), fr = policy(Kind::Friendly, true), un = policy(Kind::Unknown, true);
        CHECK(host_go(rk, false, 0, kDrawn));                              // nobody's fight is drawn: Start
        CHECK(!host_go(rk, true, 0, kDrawn));                              // the host's own fight is drawn: Cancel for all
        CHECK(!host_go(rk, false, kDrawn, kDrawn));                        // a client's Ack said its fight is drawn: Cancel for all
        CHECK(host_go(rk, false, 2, kDrawn));                              // another flag bit is not "drawn"
        for (bool hd : {false, true}) for (uint8_t cf : {uint8_t(0), kDrawn}) {   // a Friendly / Unknown host never cancels for it
            CHECK(host_go(fr, hd, cf, kDrawn)); CHECK(host_go(un, hd, cf, kDrawn));
        }
        // (the client has no decision of its own: it reports kAckFightDrawn in its Ack and starts only on the host's Start)
    }

    // ---- own pad -> own fighter for a ranked room: the same session-start test (FighterMap::own_pad_ok over FighterMap::net_ports) as Friendly Match ----
    {   // two PCs, room owner = record 0 = netplay slot 0 (it hosts), the matched player = record 1 = netplay slot 1, two COM partners; every 2 + 2 layout,
        // including the ones where the builder gives the joiner net slot 0 (the testers' control / camera swap of 0.7.0-test1)
        const uint8_t com[4] = {0, 0, 1, 1};
        const uint16_t rm[4] = {7, 12, 0, 0};
        int layouts = 0, joiner_first = 0;
        for (int mask = 0; mask < 16; mask++) {
            uint8_t team[4]; for (int r = 0; r < 4; r++) team[r] = (uint8_t)((mask >> r) & 1);
            Fight f;
            if (!build(team, com, rm, &f)) continue;
            layouts++;
            if (f.net[f.me_of_rec[1]] == 0) joiner_first++;
            int8_t port[4];
            CHECK(FighterMap::net_ports(f.net, f.pm, rm, com, 0x3u, port) == FighterMap::MAP_OK);
            for (int pc = 0; pc < 2; pc++) CHECK(FighterMap::own_pad_ok(port, f.net, f.me_of_rec[pc], pc));
            CHECK(!FighterMap::own_pad_ok(port, f.net, f.me_of_rec[0], 1) && !FighterMap::own_pad_ok(port, f.net, f.me_of_rec[1], 0));   // never the other PC's fighter
        }
        CHECK(layouts == 6 && joiner_first > 0);
    }
    {   // a ranked partner room (2 + 2 humans, one per PC): all 4 PCs, every 2 + 2 layout
        const uint8_t com[4] = {0, 0, 0, 0};
        const uint16_t rm[4] = {3, 5, 8, 9};
        int layouts = 0;
        for (int mask = 0; mask < 16; mask++) {
            uint8_t team[4]; for (int r = 0; r < 4; r++) team[r] = (uint8_t)((mask >> r) & 1);
            Fight f;
            if (!build(team, com, rm, &f)) continue;
            layouts++;
            int8_t port[4];
            CHECK(FighterMap::net_ports(f.net, f.pm, rm, com, 0xFu, port) == FighterMap::MAP_OK);
            for (int pc = 0; pc < 4; pc++)
                for (int other = 0; other < 4; other++) CHECK(FighterMap::own_pad_ok(port, f.net, f.me_of_rec[pc], other) == (other == pc));
        }
        CHECK(layouts == 6);
    }
    {   // refusals stay refusals: a stale member or a missing human never maps, so the session is refused and the game's netcode plays
        const uint8_t team[4] = {0, 1, 0, 1}, com[4] = {0, 0, 1, 1};
        const uint16_t rm[4] = {7, 12, 0, 0};
        Fight f; CHECK(build(team, com, rm, &f));
        int8_t port[4];
        Fight g = f; g.pm[g.me_of_rec[1]] = 99; CHECK(FighterMap::net_ports(g.net, g.pm, rm, com, 0x3u, port) == FighterMap::MAP_MEMBER);
        CHECK(FighterMap::net_ports(f.net, f.pm, rm, com, 0x7u, port) == FighterMap::MAP_MISSING);   // planned for 3, the room has 2 humans
        CHECK(!FighterMap::own_pad_ok(port, f.net, -1, 0) && !FighterMap::own_pad_ok(port, f.net, 9, 0));
    }

    // ==== the ranked rules ====
    // ---- the one off switch: JSTARS_NETPLAY_RANKED=1 alone acts; DETECT set explicitly still wins ----
    CHECK(detect_for(true, nullptr) == Detect::Act && detect_for(true, "") == Detect::Act);
    CHECK(detect_for(false, nullptr) == Detect::Log && detect_for(false, "") == Detect::Log);          // ranked off: log only, as before the ranked rules
    CHECK(detect_for(true, "0") == Detect::Off && detect_for(false, "1") == Detect::Act && detect_for(true, "1") == Detect::Act);
    CHECK(detect_for(true, "2") == Detect::Log);                                                       // anything else set: log only
    {   // so with RANKED=1 alone a ranked room has every ranked rule; with RANKED absent or 0 nothing changes for any room
        const Policy p = policy(effective(Kind::Ranked, detect_for(true, nullptr)), true);
        CHECK(p.link && p.full_room && p.confirmed_end && p.agree && p.host_decides && p.arm_at_sync && p.refuse_scores && !p.after_menu && !p.rearm);
        for (Kind k : {Kind::Unknown, Kind::Friendly, Kind::Ranked}) {
            const Policy q = policy(effective(k, detect_for(false, nullptr)), false);
            CHECK(q.link && q.after_menu && q.rearm && !q.full_room && !q.confirmed_end && !q.agree && !q.host_decides && !q.refuse_scores);
        }
    }
    // ---- the new rules are ranked-on only; Friendly / Unknown links never get them ----
    for (bool on : {false, true}) for (Kind k : {Kind::Friendly, Kind::Unknown}) {
        const Policy p = policy(k, on); CHECK(!p.full_room && !p.confirmed_end && !p.agree);
    }
    { const Policy p = policy(Kind::Ranked, false); CHECK(!p.link && !p.full_room && !p.confirmed_end && !p.agree); }

    // ---- the full-room rule (field: pair room 2/2, battle room 2/4 -> 4/4) ----
    CHECK(room_ready(2, 2) && !room_ready(1, 2));            // a pair room or a 1-on-1 battle room: full at 2
    CHECK(!room_ready(2, 4) && !room_ready(3, 4) && room_ready(4, 4));   // the 2v2 battle room: once, at 4
    CHECK(room_ready(2, 0) && !room_ready(1, 0));            // size not known: 2 members, as before
    CHECK(room_ready(5, 4));

    // ---- the agreement: every PC must say ranked, or none (mixed rules = no netplay, the game's own netcode) ----
    {
        const uint8_t D = 1, R = 2;   // the Ack's fight-drawn and ranked bits (the glue's handshake carries them and ANDs them)
        CHECK(client_flags(false, false, D, R) == 0 && client_flags(true, false, D, R) == D && client_flags(false, true, D, R) == R && client_flags(true, true, D, R) == (D | R));
        const Policy rk = policy(Kind::Ranked, true), fr = policy(Kind::Friendly, true), un = policy(Kind::Unknown, true);
        CHECK(host_decide(rk, false, R, R, D, R) == Go::Start);                         // both ranked, nothing drawn
        CHECK(host_decide(rk, false, 0, 0, D, R) == Go::CancelMismatch);                // the client's room is Unknown / ranked off there
        CHECK(host_decide(rk, false, R, 0, D, R) == Go::CancelMismatch);                // 3-4 PCs: one client without the rules
        CHECK(host_decide(rk, true, R, R, D, R) == Go::CancelDrawn);                    // the host's fight is on screen
        CHECK(host_decide(rk, false, R | D, R, D, R) == Go::CancelDrawn);               // a client's fight is on screen
        CHECK(host_decide(rk, true, 0, 0, D, R) == Go::CancelMismatch);                 // mismatch first (either way nobody starts)
        for (const Policy* h : {&fr, &un}) {
            for (bool hd : {false, true}) for (uint8_t f : {uint8_t(0), D}) CHECK(host_decide(*h, hd, f, f, D, R) == Go::Start);   // the behaviour before the ranked rules
            CHECK(host_decide(*h, false, R, R, D, R) == Go::CancelMismatch);            // a ranked client under a Friendly / Unknown host
            CHECK(host_decide(*h, false, R, 0, D, R) == Go::CancelMismatch);
        }
        // the old host_go agrees with host_decide whenever the PCs agree on the kind
        for (bool hd : {false, true}) for (uint8_t f : {uint8_t(0), D}) {
            CHECK(host_go(rk, hd, f, D) == (host_decide(rk, hd, (uint8_t)(f | R), R, D, R) == Go::Start));
            CHECK(host_go(fr, hd, f, D) == (host_decide(fr, hd, f, f, D, R) == Go::Start));
        }
    }

    // ---- the confirmed tail ----
    {
        const Policy rk = policy(Kind::Ranked, true), fr = policy(Kind::Friendly, true);
        const uint32_t base = 1000, ko = 1300;   // absolute ticks; KO confirmed at session tick 300
        CHECK(tick_confirmed(1300, base, 300) && tick_confirmed(1301, base, 300) && !tick_confirmed(1302, base, 300) && !tick_confirmed(1301, base, 299) && !tick_confirmed(1300, base, -1));
        CHECK(!tick_confirmed(base, base, 100));                                       // the base itself is no tick of the session
        for (uint64_t t : {0ull, 100ull, 99999ull}) CHECK(tail_step(fr, ko, 1300, base, 300, 0, t) == Tail::EndNow);   // Friendly: at once, as before
        CHECK(tail_step(rk, ko, 1300, base, 300, 1000, 1000) == Tail::Wait);           // at the KO: the tail starts
        CHECK(tail_step(rk, ko, 1329, base, 329, 1000, 2000) == Tail::Wait);           // drained but not kTailTicks past the KO
        CHECK(tail_step(rk, ko, 1330, base, 328, 1000, 2000) == Tail::Wait);           // 30 past, the newest tick not confirmed (save frame 329 above 328)
        CHECK(tail_step(rk, ko, 1330, base, 329, 1000, 2000) == Tail::EndConfirmed);   // save frame 329 at the final frame
        CHECK(tail_step(rk, ko, 1340, base, 345, 1000, 2000) == Tail::EndConfirmed);
        CHECK(tail_step(rk, ko, 1340, base, 335, 1000, 1000 + kTailMs - 1) == Tail::Wait);   // save frame 339 above 335
        CHECK(tail_step(rk, ko, 1340, base, 335, 1000, 1000 + kTailMs) == Tail::EndUnconfirmed);   // no drain in time (the other PC gone)
        CHECK(tail_step(rk, ko, 1340, base, -1, 1000, 1000 + kTailMs) == Tail::EndUnconfirmed);
        // a simulated pair in lockstep after the KO: neither may outrun the other's sent inputs; both drain, the second within the first one's inputs
        // (the margin argument: a PC ends at >= KO + kTailTicks, a PC still in its tail predicted at most 8 past the KO before its window closed)
        for (int delay = 1; delay <= 4; delay++) for (int lag = 0; lag <= 8; lag++) {
            // A predicted `lag` ticks past the KO when it learned of it; B was at the KO. Lockstep from then on: A can run tick t only once B's input for t
            // was sent (B at >= t - delay), and the other way round. B ends first once drained 30 past the KO; A must still drain on what B sent.
            // X has sent its inputs up to tick x + delay; in lockstep X runs tick x + 1 only once the other's input for it was sent.
            int a = (int)ko + lag, b = (int)ko, b_end = -1;
            for (int step = 0; step < 400 && b_end < 0; step++) {
                if (b + 1 <= a + delay) b++;
                if (b >= (int)ko + (int)kTailTicks) b_end = b;   // B is 30 past the KO, every tick it ran on A's sent inputs: B ends
                if (a + 1 <= b + delay) a++;
            }
            CHECK(b_end >= 0);
            const int b_sent = b_end + delay;         // B's inputs stop here
            CHECK((int)ko + lag <= b_sent);           // A's ticks predicted before its window closed are all covered by what B sent
            while (a + 1 <= b_sent) a++;              // A runs on what B sent
            CHECK(a >= (int)ko + (int)kTailTicks);    // ... and reaches the margin: A drains too
        }
    }

    // ---- what may be uploaded after a ranked end (from confirmed state only) ----
    {
        const Policy rk = policy(Kind::Ranked, true), rk_nogate = policy(Kind::Ranked, true, false), fr = policy(Kind::Friendly, true);
        // the end's cause from end_with's texts (the glue's match-over and disconnect texts)
        CHECK(end_cause("Match over: red wins") == EndCause::MatchOver && end_cause("Match over: time up") == EndCause::MatchOver);
        CHECK(end_cause("Opponent disconnected") == EndCause::PeerLoss && end_cause("Connection lost") == EndCause::PeerLoss);
        CHECK(end_cause("Match ended") == EndCause::LocalQuit && end_cause("Left the lobby") == EndCause::LocalQuit);
        for (const char* t : {"Desync detected: match ended", "Netplay session ended: x", "Match ended: the game stopped taking vblanks", "match cancelled: the session failed",
                              "match cancelled: this player left", "Opponent did not reach the fight: match ended", "Netplay session could not start: x", "", (const char*)nullptr})
            CHECK(end_cause(t) == EndCause::Failure);   // a desync / refusal / failure (the other PC's Cancel names it) is never a peer loss
        // the room check: still in the link's room with fewer members than the link had players
        CHECK(room_left(2, 62, 1, 62, 2) && !room_left(2, 62, 2, 62, 2));            // 1v1: the opponent left / still there (a broken link)
        CHECK(room_left(2, 62, 3, 62, 4) && !room_left(2, 62, 4, 62, 4));            // 2v2: one of four gone
        CHECK(!room_left(2, 64, 1, 62, 2) && !room_left(0, 0, 0, 62, 2) && !room_left(2, 62, 1, 0, 2));   // another room, no room, no link room
        // the rule, case by case (user decision 2026-11-29: the win for the player whose opponent quits before the KO)
        for (EndCause c : {EndCause::MatchOver, EndCause::PeerLoss, EndCause::LocalQuit, EndCause::Failure})
            for (bool t : {false, true}) for (bool l : {false, true}) CHECK(end_kind(c, t, false, l) == EndKind::NotTakenOver);
        CHECK(end_kind(EndCause::MatchOver, true, true, false) == EndKind::Confirmed);
        CHECK(end_kind(EndCause::MatchOver, false, true, false) == EndKind::ResultConfirmed && end_kind(EndCause::MatchOver, false, true, true) == EndKind::ResultConfirmed);
        CHECK(end_kind(EndCause::PeerLoss, false, true, true) == EndKind::OpponentQuit);     // the opponent quit / closed the game: the remaining PC gets the win
        CHECK(end_kind(EndCause::PeerLoss, false, true, false) == EndKind::PeerLossWait);    // everybody still in the room: a broken link, both would claim it
        CHECK(end_kind(EndCause::LocalQuit, false, true, false) == EndKind::LocalQuit && end_kind(EndCause::LocalQuit, true, true, true) == EndKind::LocalQuit);
        CHECK(end_kind(EndCause::Failure, false, true, true) == EndKind::Unconfirmed && end_kind(EndCause::Failure, true, true, false) == EndKind::Unconfirmed);
        for (EndKind k : {EndKind::Confirmed, EndKind::ResultConfirmed, EndKind::OpponentQuit, EndKind::NotTakenOver}) CHECK(!refuse_after(rk, k));   // uploads go through
        for (EndKind k : {EndKind::PeerLossWait, EndKind::LocalQuit, EndKind::Unconfirmed}) {   // refused (the quitter, a failure, an unproven loss)
            CHECK(refuse_after(rk, k)); CHECK(!refuse_after(rk_nogate, k) && !refuse_after(fr, k) && !refuse_after(Policy(), k));
        }
        {   // a 1v1 rage-quit before the KO, both PCs: the quitter left the room ("Left the lobby"), the remaining PC timed it out ("Opponent disconnected")
            const EndKind quitter = end_kind(end_cause("Left the lobby"), false, true, room_left(0, 0, 0, 62, 2));
            const EndKind stayer = end_kind(end_cause("Opponent disconnected"), false, true, room_left(2, 62, 1, 62, 2));
            CHECK(refuse_after(rk, quitter) && !refuse_after(rk, stayer));
        }
        {   // a cut link (nobody quit): both PCs time each other out, both still in the room: neither gets a win (no double win)
            const EndKind k = end_kind(end_cause("Opponent disconnected"), false, true, room_left(2, 62, 2, 62, 2));
            CHECK(k == EndKind::PeerLossWait && refuse_after(rk, k));
        }
        {   // a desync: the finding PC sends its Cancel first, so the other one ends "match cancelled: ...": both refused
            CHECK(refuse_after(rk, end_kind(end_cause("Desync detected: match ended"), false, true, false)));
            CHECK(refuse_after(rk, end_kind(end_cause("match cancelled: the session failed"), false, true, true)));
        }
        {   // 2v2: one leaver is no end (the match plays on to its confirmed KO); a second loss = "Connection lost": the win only if the room shows them gone
            CHECK(end_kind(end_cause("Connection lost"), false, true, room_left(2, 62, 2, 62, 4)) == EndKind::OpponentQuit);
            CHECK(end_kind(end_cause("Connection lost"), false, true, room_left(2, 62, 4, 62, 4)) == EndKind::PeerLossWait);
        }
        {   // PeerLossWait: released at once when the room shows the leaver within kLeaveWaitMs; after that an ordinary refusal
            AfterRefusal w; w.start(62, 1000, 2);
            CHECK(w.poll(62, 1100, 2) && !w.released_by_leave);
            CHECK(!w.poll(62, 1200, 1) && w.released_by_leave && !w.on);
            CHECK(!w.poll(62, 1300, 1) && !w.released_by_leave);                      // one line only
            w.start(62, 1000, 2); CHECK(w.poll(62, 1000 + kLeaveWaitMs, 1) && !w.released_by_leave);   // too late: stays refused
            CHECK(w.poll(0, 5000 + kLeaveWaitMs, 0));                                  // no room: still refused (members of no room do not count)
            AfterRefusal q; q.start(62, 1000); CHECK(q.poll(62, 1100, 1) && !q.released_by_leave);   // a LocalQuit / Unconfirmed refusal ignores the count
        }
        AfterRefusal ar;
        CHECK(!ar.on && !ar.poll(60, 0));
        ar.start(62, 1000);
        CHECK(ar.on && ar.poll(62, 2000) && ar.poll(0, 60000));                       // that room, or no room (the menu after it)
        CHECK(!ar.poll(64, 3000) && !ar.on && !ar.poll(62, 3001));                   // another room: over for good
        {   // NO time limit while this PC is in the link's room (the native fight goes on there, its result scene comes later)
            AfterRefusal h; h.start(62, 1000);
            for (uint64_t t : {2000ull, 1000ull + 119999ull, 1000ull + 120000ull, 1000ull + 600000ull, 1000ull + 3600000ull}) CHECK(h.poll(62, t, 2));
            // the case: a desync 20 s in, the native continuation and its result scene 2+ minutes later, still in the room: refused
            AfterRefusal d; d.start(62, 20000); CHECK(d.poll(62, 20000 + 150000, 2) && d.poll(62, 20000 + 300000, 2));
            // no room: kNoRoomMs from leaving the room, not from the end
            AfterRefusal n; n.start(62, 1000);
            CHECK(n.poll(62, 500000) && n.poll(0, 600000) && n.poll(0, 600000 + kNoRoomMs - 1) && !n.poll(0, 600000 + kNoRoomMs) && !n.on);
            // a room-view gap back into the room restarts the no-room clock
            AfterRefusal gp; gp.start(62, 1000);
            CHECK(gp.poll(0, 10000) && gp.poll(62, 10000 + kNoRoomMs - 10) && gp.poll(0, 10000 + kNoRoomMs) && gp.poll(0, 10000 + 2 * kNoRoomMs - 1) && !gp.poll(0, 10000 + 3 * kNoRoomMs));
            // ended in no room (the quitter left the room first): kNoRoomMs from the first poll
            AfterRefusal z; z.start(62, 1000); CHECK(z.poll(0, 1100) && z.poll(0, 1100 + kNoRoomMs - 1) && !z.poll(0, 1100 + kNoRoomMs));
            AfterRefusal o; o.start(62, 1000); CHECK(!o.poll(70, 1000 + 999999) && !o.on);   // another room: at once
        }
    }

    // ==== ====
    {   // M2: "Left the lobby" after the OTHER player left the room (native_poll's 10 s away close) is a peer loss: the remaining PC gets the win
        CHECK(end_cause_room(EndCause::LocalQuit, "Left the lobby", true) == EndCause::PeerLoss);
        CHECK(end_cause_room(EndCause::LocalQuit, "Left the lobby", false) == EndCause::LocalQuit);   // this PC left
        CHECK(end_cause_room(EndCause::LocalQuit, "Match ended", true) == EndCause::LocalQuit);       // F9 / the menus' end stays this player's quit
        for (EndCause c : {EndCause::MatchOver, EndCause::PeerLoss, EndCause::Failure}) CHECK(end_cause_room(c, "Left the lobby", true) == c);
        CHECK(end_cause_room(EndCause::LocalQuit, nullptr, true) == EndCause::LocalQuit);
        const Policy rk = policy(Kind::Ranked, true);
        // the race: the stayer's room shows 1 of 2 for 10 s before the session's disconnect timeout
        const bool left = room_left(2, 62, 1, 62, expected_players(2, 0));
        const EndKind stayer = end_kind(end_cause_room(end_cause("Left the lobby"), "Left the lobby", left), false, true, left);
        CHECK(stayer == EndKind::OpponentQuit && !refuse_after(rk, stayer));
        // the leaver itself: no room any more, its own close (peer_left false): LocalQuit, refused
        const bool l2 = room_left(0, 0, 0, 62, 2);
        CHECK(end_kind(end_cause_room(end_cause("Left the lobby"), "Left the lobby", l2), false, true, l2) == EndKind::LocalQuit);
    }
    {   // M3: after a confirmed KO, a quit (F9 in the tail) or a peer loss keeps the result; a failure does not
        const Policy rk = policy(Kind::Ranked, true);
        CHECK(end_kind(EndCause::LocalQuit, false, true, false, true) == EndKind::ResultConfirmed);
        CHECK(end_kind(EndCause::PeerLoss, false, true, false, true) == EndKind::ResultConfirmed);
        CHECK(end_kind(EndCause::PeerLoss, false, true, true, true) == EndKind::ResultConfirmed);
        CHECK(end_kind(EndCause::Failure, false, true, true, true) == EndKind::Unconfirmed);       // a desync after the KO: no result
        CHECK(end_kind(EndCause::MatchOver, true, true, false, true) == EndKind::Confirmed);
        CHECK(end_kind(EndCause::LocalQuit, false, false, false, true) == EndKind::NotTakenOver);
        CHECK(end_kind(EndCause::LocalQuit, false, true, false, false) == EndKind::LocalQuit);     // before the KO: still this player's quit
        CHECK(!refuse_after(rk, end_kind(EndCause::LocalQuit, false, true, false, true)));        // the loser cannot dodge the loss by F9 in the tail
    }
    {   // M4: 2v2, one player left (the match went on), later a cut link with nobody new gone: no win; a real second leaver: the win
        CHECK(expected_players(4, 0) == 4 && expected_players(4, 1) == 3 && expected_players(2, 0) == 2 && expected_players(2, 5) == 1 && expected_players(4, -1) == 4);
        CHECK(!room_left(2, 62, 3, 62, expected_players(4, 1)));                     // 3 of 4 after the first leaver: nobody new gone
        CHECK(room_left(2, 62, 2, 62, expected_players(4, 1)));                      // a second player gone from the room
        CHECK(end_kind(end_cause("Connection lost"), false, true, room_left(2, 62, 3, 62, expected_players(4, 1))) == EndKind::PeerLossWait);
        CHECK(end_kind(end_cause("Connection lost"), false, true, room_left(2, 62, 2, 62, expected_players(4, 1))) == EndKind::OpponentQuit);
        // the wait's own baseline is the same number: released when the room shows fewer than 3
        AfterRefusal w; w.start(62, 1000, expected_players(4, 1));
        CHECK(w.poll(62, 1100, 3) && !w.poll(62, 1200, 2) && w.released_by_leave);
    }
    {   // M5: held after an allowed end until every other PC reported; a failure reported there refuses
        const Policy rk = policy(Kind::Ranked, true), fr = policy(Kind::Friendly, true), ng = policy(Kind::Ranked, true, false);
        for (EndKind k : {EndKind::Confirmed, EndKind::ResultConfirmed}) { CHECK(watch_after(rk, k) && !watch_after(fr, k) && !watch_after(ng, k) && !watch_after(Policy(), k)); }
        for (EndKind k : {EndKind::OpponentQuit, EndKind::PeerLossWait, EndKind::LocalQuit, EndKind::Unconfirmed, EndKind::NotTakenOver}) CHECK(!watch_after(rk, k));
        CHECK(report_of(EndKind::Unconfirmed) == Report::Failed);
        for (EndKind k : {EndKind::Confirmed, EndKind::ResultConfirmed, EndKind::OpponentQuit, EndKind::PeerLossWait, EndKind::NotTakenOver, EndKind::MixedLoss}) CHECK(report_of(k) == Report::Clean);
        CHECK(report_of(EndKind::LocalQuit) == Report::Quit);                          // round 2 (R2-H1): the quitter tells the other PC
        const uint64_t until = 1000 + kWatchMs;
        CHECK(watch_step(0x02, 0, 0, 1000, until) == Watch::Wait);
        CHECK(watch_step(0x02, 0x02, 0, 1100, until) == Watch::Allow);
        CHECK(watch_step(0x02, 0, 0x02, 1100, until) == Watch::Refuse);
        CHECK(watch_step(0x02, 0x02, 0x02, 1100, until) == Watch::Refuse);           // a failure wins
        CHECK(watch_step(0x02, 0, 0, until, until) == Watch::AllowTimeout);           // no report: no failure arrived before the sessions ended
        CHECK(watch_step(0x02, 0, 0x02, until + 5, until) == Watch::Refuse);
        CHECK(watch_step(0, 0, 0, 1000, until) == Watch::Allow);                      // nobody left to report (the other PC gone)
        CHECK(watch_step(0x0E, 0x06, 0, 1100, until) == Watch::Wait && watch_step(0x0E, 0x0E, 0, 1100, until) == Watch::Allow);   // 2v2: every remote
        CHECK(watch_step(0x0E, 0x0E, 0x10, 1100, until) == Watch::Allow);            // a peer not expected (gone) does not count
        CHECK(kWatchMs > kTailMs);                                                   // covers the slower PC's tail
        // the wire
        uint8_t b[kReportLen]; encode_report('R', 0x1122334455667788ull, 0xA1B2C3D4u, Report::Failed, b);
        uint64_t s = 0; uint32_t m = 0; Report r = Report::None;
        CHECK(decode_report('R', b, sizeof b, &s, &m, &r) && s == 0x1122334455667788ull && m == 0xA1B2C3D4u && r == Report::Failed);
        CHECK(!decode_report('R', b, sizeof b - 1, &s, &m, &r) && !decode_report('P', b, sizeof b, &s, &m, &r));
        b[13] = 0; CHECK(!decode_report('R', b, sizeof b, &s, &m, &r)); b[13] = 4; CHECK(!decode_report('R', b, sizeof b, &s, &m, &r));
        encode_report('R', 7, 1, Report::Clean, b); CHECK(decode_report('R', b, sizeof b, &s, &m, &r) && s == 7 && m == 1 && r == Report::Clean);
        // the received reports: per match, per peer; a report of another match starts over
        Reports rp; CHECK(rp.clean_of(0) == 0 && rp.failed_of(0) == 0);
        rp.got(0, 1, Report::Clean); rp.got(0, 1, Report::Clean); CHECK(rp.clean_of(0) == 0x02 && rp.failed_of(0) == 0 && rp.clean_of(1) == 0);
        rp.got(0, 2, Report::Failed); CHECK(rp.failed_of(0) == 0x04 && rp.clean_of(0) == 0x02);
        rp.got(1, 3, Report::Clean); CHECK(rp.clean_of(1) == 0x08 && rp.clean_of(0) == 0 && rp.failed_of(0) == 0);
        rp.got(1, 9, Report::Failed); CHECK(rp.failed_of(1) == 0);                    // no such peer
        // the case: A drains and ends Confirmed; B finds the desync around the KO a moment later and ends Unconfirmed: A is refused
        {
            const EndKind a = end_kind(end_cause("Match over: red wins"), true, true, false, true);
            const EndKind bk = end_kind(end_cause("Desync detected: match ended"), false, true, false, true);
            CHECK(a == EndKind::Confirmed && watch_after(rk, a) && refuse_after(rk, bk));
            Reports at_a; at_a.got(0, 1, report_of(bk));
            CHECK(watch_step(0x02, at_a.clean_of(0), at_a.failed_of(0), 2000, 1000 + kWatchMs) == Watch::Refuse);
            AfterRefusal ra; ra.start(62, 2000); CHECK(ra.poll(62, 2000 + 600000, 2));   // and that refusal lasts while A is in the room
        }
    }
    // ---- second round ----------------------------------------------------------------------------------------------------------------------------
    {   // R2-H1: F9 (or the menus' end) before a confirmed KO, the quitter stays in the room: the OTHER PC gets the win, the quitter stays refused
        const Policy rk = policy(Kind::Ranked, true);
        const uint8_t owner2[4] = { 0, 1, 0xFF, 0xFF };          // 1v1: slot 0 = host (peer 0), slot 1 = client (peer 1)
        // A (client, peer 1) holds F9: LocalQuit, refused, and its end report says Quit
        const EndKind a = end_kind(end_cause("Match ended"), false, true, room_left(2, 62, 2, 62, 2));
        CHECK(a == EndKind::LocalQuit && refuse_after(rk, a) && report_of(a) == Report::Quit);
        uint8_t b[kReportLen]; encode_report('R', 0xABCDull, 0, report_of(a), b);
        uint64_t sid = 0; uint32_t mk = 9; Report r = Report::None;
        CHECK(decode_report('R', b, sizeof b, &sid, &mk, &r) && sid == 0xABCDull && mk == 0 && r == Report::Quit);
        // B (host): the report arrives (before or after B's own end); B ends "Opponent disconnected" with A still listed in the room
        Reports at_b; at_b.got(mk, 1, r); at_b.got(mk, 1, r);    // duplicates are no-ops
        CHECK(at_b.quit_of(0) == 0x02 && at_b.clean_of(0) == 0 && at_b.failed_of(0) == 0);
        const uint8_t need = quit_needed(0x02, owner2, 0x02);    // A's slot 1 gone = peer 1
        CHECK(need == 0x02 && quit_by(need, at_b.quit_of(0)));
        const bool left_b = room_left(2, 62, 2, 62, 2);
        CHECK(!left_b);
        const EndKind bk = end_kind(end_cause("Opponent disconnected"), false, true, left_b, false, quit_by(need, at_b.quit_of(0)));
        CHECK(bk == EndKind::OpponentQuit && !refuse_after(rk, bk) && !watch_after(rk, bk));
        // without the Quit report (the old behaviour) B was refused: no result for anybody
        CHECK(end_kind(end_cause("Opponent disconnected"), false, true, left_b, false, quit_by(need, 0)) == EndKind::PeerLossWait);
        // only one PC can upload: the quitter stays refused however long it stays, also if it got a Quit of B's (it never waits for one)
        { AfterRefusal qa; qa.start(62, 1000, 0, 0x01, 0); CHECK(qa.poll(62, 2000, 2, 0x01) && qa.poll(62, 1000 + 3600000, 2, 0x01) && !qa.released_by_quit); }
        // the report came AFTER B's end: PeerLossWait is released by it within kLeaveWaitMs
        { AfterRefusal w; w.start(62, 1000, expected_players(2, 0), need, 0);
          CHECK(w.poll(62, 1100, 2, 0) && !w.released_by_quit);
          CHECK(w.poll(62, 1200, 2, 0x01) && !w.released_by_quit);             // a Quit of a PC that is not the gone one does not count
          CHECK(!w.poll(62, 1300, 2, 0x02) && w.released_by_quit && !w.released_by_leave && !w.on); }
        { AfterRefusal w; w.start(62, 1000, 2, need, 0); CHECK(!w.poll(0, 1300, 99, 0x02) && w.released_by_quit); }   // in no room too (it is the stayer's win)
        { AfterRefusal w; w.start(62, 1000, 2, need, 0);                       // a late Quit (after the wait) no longer releases: an ordinary refusal
          CHECK(w.poll(62, 1000 + kLeaveWaitMs, 2, 0x02) && !w.released_by_quit && w.poll(62, 1000 + kLeaveWaitMs + 600000, 2, 0x02)); }
        { AfterRefusal w; w.start(62, 1000, 2, 0, 0); CHECK(w.poll(62, 1100, 2, 0xFF)); }   // nobody to wait for: never by quit
        // a forged / late / duplicate Quit of an OLDER match cannot release a newer one (Reports keeps the newest match; the glue also takes only
        // the link's session id and its current match number)
        { Reports rp; rp.got(1, 1, Report::Clean); rp.got(0, 1, Report::Quit); CHECK(rp.quit_of(1) == 0 && rp.quit_of(0) == 0 && rp.clean_of(1) == 0x02); }
        { Reports rp; rp.got(3, 1, Report::Quit); CHECK(rp.quit_of(2) == 0 && rp.quit_of(3) == 0x02); }   // another match's Quit never reads as this one's
        // a Quit report is no failure: an allowed end's hold counts it as a clean end (the glue passes clean | quit)
        { Reports rp; rp.got(0, 1, Report::Quit); CHECK(watch_step(0x02, rp.clean_of(0) | rp.quit_of(0), rp.failed_of(0), 1100, 1000 + kWatchMs) == Watch::Allow); }
        // after a confirmed KO nothing changes: a quit there is ResultConfirmed (Clean report), not a Quit
        CHECK(report_of(end_kind(end_cause("Match ended"), false, true, false, true)) == Report::Clean);
        // quit_needed: no slot gone yet (the room-close path) = every remote; owners outside the remotes do not count
        CHECK(quit_needed(0, owner2, 0x02) == 0x02 && quit_needed(0x01, owner2, 0x02) == 0x02 && !quit_by(0, 0xFF));
        const uint8_t owner4[4] = { 0, 1, 2, 3 };
        CHECK(quit_needed(0x0C, owner4, 0x0E) == 0x0C && !quit_by(0x0C, 0x04) && quit_by(0x0C, 0x0C));
        // 2v2: both opponents (c, d) gone; a / b get the win only when both reported Quit (or the room shows them gone)
        const uint8_t team[4] = { 0, 0, 1, 1 };
        CHECK(end_kind(end_cause("Connection lost"), false, true, false, false, quit_by(0x0C, 0x0C), gone_other_team(4, 0x0C, 0x01, team)) == EndKind::OpponentQuit);
        CHECK(end_kind(end_cause("Connection lost"), false, true, false, false, quit_by(0x0C, 0x04), gone_other_team(4, 0x0C, 0x01, team)) == EndKind::PeerLossWait);
    }
    {   // R2-M1: 2v2, one leaver on EACH team: neither remaining PC may upload
        const Policy rk = policy(Kind::Ranked, true);
        const uint8_t team[4] = { 0, 0, 1, 1 };                   // team X = slots 0, 1 (a, b); team Y = 2, 3 (c, d)
        const uint8_t unk[4] = { 0, 0, kTeamUnknown, 1 };
        CHECK(gone_other_team(2, 0, 0x01, unk) && gone_other_team(2, 0x02, 0x01, team));   // 2 players: the other PC is the opponent, as before
        CHECK(gone_other_team(4, 0x0C, 0x01, team) && gone_other_team(4, 0x0C, 0x02, team));  // both of team Y gone: a and b may win
        CHECK(gone_other_team(4, 0x03, 0x04, team) && gone_other_team(4, 0x04, 0x01, team));
        CHECK(!gone_other_team(4, 0x09, 0x02, team) && !gone_other_team(4, 0x09, 0x04, team)); // a and d gone: b (X) and c (Y) both refused
        CHECK(!gone_other_team(4, 0x0C, 0x04, team));                                         // gone slots include this PC's own
        CHECK(!gone_other_team(4, 0, 0x01, team) && !gone_other_team(4, 0x0C, 0, team));     // nothing known gone / no local slot: no guess
        CHECK(!gone_other_team(4, 0x0C, 0x01, unk) && !gone_other_team(4, 0x02, 0x04, unk));  // a team not readable: refused
        // the case: a leaves (GoOn, gone_ok 1), later d leaves: b and c end "Connection lost", the room shows 2 of 3 expected
        const bool left = room_left(2, 62, 2, 62, expected_players(4, 1));
        CHECK(left);   // before the fix both were OpponentQuit
        const EndKind kb = end_kind(end_cause("Connection lost"), false, true, left, false, false, gone_other_team(4, 0x09, 0x02, team));
        const EndKind kc = end_kind(end_cause("Connection lost"), false, true, left, false, false, gone_other_team(4, 0x09, 0x04, team));
        CHECK(kb == EndKind::MixedLoss && kc == EndKind::MixedLoss && refuse_after(rk, kb) && refuse_after(rk, kc) && !watch_after(rk, kb));
        CHECK(report_of(kb) == Report::Clean);                    // no failure claimed: nobody desynced
        CHECK(end_kind(end_cause("Connection lost"), false, true, left, false, true, false) == EndKind::MixedLoss);   // Quit reports do not override it
        CHECK(end_kind(end_cause("Connection lost"), false, true, left, true, false, false) == EndKind::ResultConfirmed); // a confirmed KO stands
        // MixedLoss is refused without a release (no wait_players)
        AfterRefusal w; w.start(62, 1000); CHECK(w.poll(62, 1100, 1, 0xFF) && !w.released_by_leave && !w.released_by_quit);
        CHECK(std::strstr(end_kind_text(EndKind::MixedLoss), "refused") != nullptr);
        CHECK(end_kind(EndCause::PeerLoss, false, true, true) == EndKind::OpponentQuit);   // the default (2 players) is unchanged
    }
    {   // R2-L2: an older match's straggler no longer wipes the current match's reports (a Failed one kept)
        Reports rp; rp.got(1, 1, Report::Failed); rp.got(0, 1, Report::Clean);
        CHECK(rp.failed_of(1) == 0x02 && rp.clean_of(0) == 0 && rp.clean_of(1) == 0);
        CHECK(watch_step(0x02, rp.clean_of(1), rp.failed_of(1), 1100, 1000 + kWatchMs) == Watch::Refuse);
        rp.got(2, 2, Report::Clean); CHECK(rp.failed_of(1) == 0 && rp.clean_of(2) == 0x04);     // a newer match starts over
        Reports z; z.got(0, 1, Report::Clean); CHECK(z.clean_of(0) == 0x02);                     // match 0 is a real match (no sentinel trap)
    }
    {   // L3 / L6: the texts
        CHECK(std::strstr(off_text(), "JSTARS_NETPLAY_RANKED=1 turns it on") && !std::strstr(off_text(), "DETECT"));
        CHECK(size_unknown(0) && size_unknown(-1) && !size_unknown(2) && !size_unknown(4));
    }
    std::printf("ranked_room_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
