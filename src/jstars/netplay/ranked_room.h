// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// ranked_room.h -- netplay in the game's own Ranked Match, as pure code (host test: tests/ranked_room_test.cpp; the glue applies it). By default
// it only LOGS what kind of room each online room is and pairs every room exactly as a Friendly one; JSTARS_NETPLAY_RANKED_DETECT=1 acts on the
// kind, and JSTARS_NETPLAY_RANKED=1 then gives ranked rooms netplay.
//   - Ranked and Friendly Match may meet in the same kind of online room, so the room view alone cannot tell them apart. The scene that drives
//     the game's matching differs: the Friendly Match room scene and its ranked sibling. The glue reports which scene's per-frame update ran (as
//     ids: Targets, filled from the fight-state / menu map, M0; none known yet). A room once seen Friendly stays Friendly, and a kind learned
//     after a link opened is only logged (it never closes the link).
//   - A ranked room goes from full to the fight in seconds: the HOST decides once whether a ranked match may start (its own fight and every
//     client's Ack flag "fight drawn"); on a ranked link the takeover of the game's fight arms only at the session's first save, which the
//     session makes only once every remote is connected, so a PC whose peer never starts never leaves the game's own netcode.
//   - After a ranked match the game's own ranked flow continues: no after-match menu, no re-arm on that link.
//   - Score uploads: on a ranked link, while its session runs, the glue REFUSES them (the request is dropped and the game sees "server
//     unavailable"; nothing is sent later). The session ends at the first confirmed tick with a winner, before the game's own result scene, so
//     a normal fight is expected to upload after it. Friendly sessions never refuse.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace JStars::Netplay::Ranked {

static const char* const kKeyRanked = "JSTARS_NETPLAY_RANKED";           // 1 = netplay in ranked rooms (acts on the kind by itself, detect_for); absent / 0 = no ranked rules
static const char* const kKeyDetect = "JSTARS_NETPLAY_RANKED_DETECT";    // absent: log only (default); 1 = act on the kind; 0 = no observer at all
static const char* const kKeyTargets = "JSTARS_NETPLAY_RANKED_TG";       // the scene update ids (M0 map), hex: "ranked1,ranked2;friendly1,friendly2"
static const char* const kKeyScoreGate = "JSTARS_NETPLAY_SCORE_GATE";    // 0 = no score refusal on ranked links

inline bool on_flag(const char* v) { return v && v[0] == '1' && !v[1]; }
inline bool off_flag(const char* v) { return v && v[0] == '0' && !v[1]; }

enum class Detect : uint8_t { Off = 0, Log, Act };
inline Detect detect_mode(const char* v) { return off_flag(v) ? Detect::Off : on_flag(v) ? Detect::Act : Detect::Log; }
// The detection mode for JSTARS_NETPLAY_RANKED (ranked_on) and JSTARS_NETPLAY_RANKED_DETECT (v; null or empty = not set): RANKED=1 alone acts on
// the kind, so JSTARS_NETPLAY_RANKED is the one off switch; DETECT=0 / any other value set explicitly still wins.
inline Detect detect_for(bool ranked_on, const char* v) { return v && *v ? detect_mode(v) : ranked_on ? Detect::Act : Detect::Log; }
inline const char* detect_text(Detect d) { return d == Detect::Act ? "on (acts on the room kind)" : d == Detect::Log ? "log only (every room is paired as before)" : "off"; }

// The scene update ids: seeing one means that scene runs now. A 0 entry is unused and never matches. The PS4 ids come from the M0 map (none
// known yet: all 0 until then, or set by JSTARS_NETPLAY_RANKED_TG).
struct Targets { uint32_t ranked[2] = { 0, 0 }; uint32_t friendly[2] = { 0, 0 }; };
// Evidence bits: which target ran (F0 F1 R0 R1); 0 = not a target.
enum : uint8_t { kEvF0 = 1, kEvF1 = 2, kEvR0 = 4, kEvR1 = 8 };
inline uint8_t evidence_of(const Targets& tg, uint32_t t)
{
    if (!t) return 0;
    return (uint8_t)((t == tg.friendly[0] ? kEvF0 : 0) | (t == tg.friendly[1] ? kEvF1 : 0) | (t == tg.ranked[0] ? kEvR0 : 0) | (t == tg.ranked[1] ? kEvR1 : 0));
}
inline bool ev_ranked(uint8_t e) { return (e & (kEvR0 | kEvR1)) != 0; }
inline bool ev_friendly(uint8_t e) { return (e & (kEvF0 | kEvF1)) != 0; }
// "a,b;c,d" (hex, 0x optional; one or two per side, nonzero, no target on both sides). False (t unchanged) when it does not read as that.
inline bool parse_targets(const char* s, Targets* t)
{
    if (!s || !*s) return false;
    Targets n; n.ranked[0] = n.ranked[1] = n.friendly[0] = n.friendly[1] = 0;
    uint32_t* side = n.ranked; int k = 0;
    for (const char* q = s;;) {
        char* e = nullptr;
        const unsigned long v = std::strtoul(q, &e, 16);
        if (e == q || !v || v > 0xFFFFFFFFul || k >= 2) return false;
        side[k++] = (uint32_t)v;
        if (*e == ',') { q = e + 1; continue; }
        if (*e == ';' && side == n.ranked) { side = n.friendly; k = 0; q = e + 1; continue; }
        if (*e) return false;
        break;
    }
    if (!n.ranked[0] || !n.friendly[0]) return false;
    for (uint32_t r : n.ranked) for (uint32_t f : n.friendly) if (r && r == f) return false;
    *t = n;
    return true;
}

enum class Kind : uint8_t { Unknown = 0, Friendly, Ranked };
inline const char* kind_text(Kind k) { return k == Kind::Ranked ? "ranked" : k == Kind::Friendly ? "friendly" : "unknown"; }

// A scene counts while its update ran in the last kFreshMs (a stamp newer than `now`, a read race, has age 0). Both fresh: Friendly wins (a
// Friendly room scene is never part of the Rank Match flow; the ranked sibling may be part of a Friendly one). Neither: Unknown.
constexpr uint64_t kFreshMs = 2000;
inline bool fresh(uint64_t now, uint64_t ts) { return ts && (ts >= now || now - ts < kFreshMs); }
inline Kind kind_now(uint64_t now, uint64_t ranked_ms, uint64_t friendly_ms)
{
    if (fresh(now, friendly_ms)) return Kind::Friendly;
    return fresh(now, ranked_ms) ? Kind::Ranked : Kind::Unknown;
}
// The kind of the online room this game is in, for that room's whole life: Friendly as soon as the Friendly scene was seen in it (then for good),
// Ranked while only the ranked scene was seen. A new room (or none) starts Unknown. ev = the evidence bits seen while in this room (for the log).
struct RoomKind {
    uint64_t room = 0; Kind kind = Kind::Unknown; uint8_t ev = 0;
    // true when the kind changed (one log line)
    bool see(uint64_t r, Kind now, uint8_t evidence = 0)
    {
        if (r != room) { room = r; kind = Kind::Unknown; ev = 0; }
        if (!r) return false;
        ev |= evidence;
        if (kind == Kind::Friendly || now == Kind::Unknown || now == kind) return false;   // Friendly is final
        kind = now;
        return true;
    }
};
// The kind the rules use: the detected one only when the detection acts.
inline Kind effective(Kind k, Detect d) { return d == Detect::Act ? k : Kind::Unknown; }

// What a link of this kind may do. A link takes its rules at the open and keeps them; a later change of the room's kind is logged only.
struct Policy {
    bool link = true;          // a netplay link may open for this room
    bool after_menu = true;    // the after-match menu (Fight again / Select character, JSTARS_NETPLAY_PICK) may open
    bool rearm = true;         // the next match is armed on the same link after one ended (or followed from the other PC)
    bool host_decides = false; // the host cancels instead of Start when a fight is already drawn (its own, or a client's Ack flag)
    bool arm_at_sync = false;  // the takeover arms at the session's first save (every remote connected), not at the session start
    bool refuse_scores = false;// the glue refuses score uploads while this link's session runs
    bool full_room = false;    // the link opens only once the room is full (members == the room's own size): see room_ready
    bool confirmed_end = false;// the session ends only on a confirmed tail (tail_step): the state the game's result scene reads is confirmed
    bool agree = false;        // the host refuses the match unless every PC says its link has the ranked rules (Ack "ranked"): mixed rules = no netplay
};
inline Policy policy(Kind effective_kind, bool ranked_on, bool score_gate = true)
{
    Policy p;
    if (effective_kind != Kind::Ranked) return p;   // Friendly / Unknown: the Friendly rules
    p.after_menu = false; p.rearm = false;
    p.link = ranked_on; p.host_decides = ranked_on; p.arm_at_sync = ranked_on; p.refuse_scores = ranked_on && score_gate;
    p.full_room = ranked_on; p.confirmed_end = ranked_on; p.agree = ranked_on;
    return p;
}
enum class Reaction : uint8_t { None, LogOnly };
// The room's kind changed while this PC is in it (with or without a link): never a close, never a give-up.
inline Reaction on_kind_change(Kind before, Kind after) { return before == after ? Reaction::None : Reaction::LogOnly; }

// The host's single go / cancel before its Start. A client follows it: it never cancels on its own for a drawn fight (an Unknown client cannot).
inline bool host_go(const Policy& p, bool host_fight_drawn, uint8_t client_ack_flags, uint8_t drawn_bit)
{
    return !(p.host_decides && (host_fight_drawn || (client_ack_flags & drawn_bit)));
}
// Score uploads are refused exactly while a ranked link's session runs (a Friendly or Unknown session never refuses).
inline bool refuse_uploads(const Policy& p, bool session_running) { return p.refuse_scores && session_running; }

// JSTARS_NETPLAY_RANKED=1 alone turns it on (detect_for; DETECT=0 set explicitly still keeps it off)
inline const char* off_text() { return "ranked room: netplay is off for Ranked Match (JSTARS_NETPLAY_RANKED=1 turns it on): the game's own netcode plays"; }
inline const char* late_text() { return "Netplay off for this ranked fight: it was already on screen when the netplay link was ready (the game's own netcode plays it)"; }

// ---- Ranked rooms of 2 and 4 ---------------------------------------------------------------------------------------------------------
// Partners in a Rank Match first meet in a PAIR room (a room of 2: the partner found it and joined), then the pair's owner searches again and
// creates the BATTLE room (a room of 4) while still in the pair room, the partner follows, and both wait there for an opposing pair.
//   - A ranked room of 2 can be a pair room (partners, never opponents) or a 1-on-1 battle room; its count does not tell them apart. A pair room
//     never starts a fight: its link only arms and closes when the game moves on to the battle room (1 s away).
//   - A 2v2 ranked battle room fills 2 -> 4 and the game starts the fight soon after the 4th: the link opens only when the room is FULL
//     (room_ready), once, for everyone (at 2 of 4 it would pair the two partners, and the re-plan at 4 comes too late for a ranked start).

// The room is ready for a ranked link: full (its own size; the room view reports it). A room whose size is not known (0) needs 2 members.
inline bool room_ready(int members, int max) { return max > 0 ? members >= max : members >= 2; }
// A ranked room whose size the room view does not know (max 0) opens at 2 members; logged once per room (size_unknown_text)
inline bool size_unknown(int max) { return max <= 0; }
inline const char* size_unknown_text() { return "ranked room: the room view reports no room size (0): the link opens at 2 members (if this is a 2 vs 2 battle room, it would pair the two partners)"; }
inline const char* full_text() { return "ranked room: the netplay link waits until the room is full (a pair room of 2 partners never fights; a 2 vs 2 room opens once, at 4)"; }

// The Ack flags a client sends in the session handshake (the bits are the handshake's: "fight drawn", "ranked rules"): its fight is already
// drawn; its link has the ranked rules.
inline uint8_t client_flags(bool fight_drawn, bool ranked_link, uint8_t drawn_bit, uint8_t ranked_bit)
{
    return (uint8_t)((fight_drawn ? drawn_bit : 0) | (ranked_link ? ranked_bit : 0));
}
// The host's single decision before its Start; every PC follows it. any / all = the OR / the AND of the acked clients' flags.
//   CancelMismatch: this host has the ranked rules and a client does not (its room Unknown, ranked off or detection off there), or a client has
//     them and this host does not. The PCs disagree whether this is a Rank Match: no netplay, the game's own netcode plays (nothing was taken over).
//   CancelDrawn: a ranked link whose fight is already on screen on some PC (the late-arm rule).
// A Friendly / Unknown host with Friendly / Unknown clients always starts.
enum class Go : uint8_t { Start = 0, CancelMismatch, CancelDrawn };
inline Go host_decide(const Policy& host, bool host_fight_drawn, uint8_t any, uint8_t all, uint8_t drawn_bit, uint8_t ranked_bit)
{
    if (host.agree ? !(all & ranked_bit) : (any & ranked_bit) != 0) return Go::CancelMismatch;
    if (host.host_decides && (host_fight_drawn || (any & drawn_bit))) return Go::CancelDrawn;
    return Go::Start;
}
inline const char* mismatch_text() { return "Netplay off for this ranked fight: the PCs do not agree that this is a Rank Match room (the game's own netcode plays it)"; }

// The confirmed tail. A ranked session does not end at the first confirmed KO tick T as a Friendly one does. From T on the session predicts
// nothing more (prediction window 0: a tick runs only on every PC's real inputs), and the session ends once
//   (a) the newest tick this PC ran is confirmed (its save frame is at or below the session's confirmed frame, tick_confirmed), and
//   (b) it is at least kTailTicks past T.
// (a) makes the state the game's own result scene reads (and uploads its result from) a confirmed one, the same on every PC. (b) is the margin
// that lets the other PC drain too: a PC that ends stops sending inputs, and a PC still in its tail ran (or predicted, before its window closed)
// at most the old window (8 ticks) past T, all below what the ended PC sent. No drain within kTailMs (the other PC gone, packets lost):
// EndUnconfirmed.
constexpr uint32_t kTailTicks = 30;     // 1 s of the KO's own finish (the fight is decided there)
constexpr uint64_t kTailMs = 5000;
// The newest tick is confirmed when its save frame (tick - base - 1) is AT or below the session's confirmed frame `ff` (held below the first
// incorrect one; -1 = none yet): every input up to that frame is real, and no Load can change that state.
inline bool tick_confirmed(uint32_t tick, uint32_t base, int ff) { return ff >= 0 && tick > base && (int)(tick - base) - 1 <= ff; }
enum class Tail : uint8_t { EndNow = 0, Wait, EndConfirmed, EndUnconfirmed };
inline Tail tail_step(const Policy& p, uint32_t ko_tick, uint32_t done, uint32_t base, int ff, uint64_t since_ms, uint64_t now_ms)
{
    if (!p.confirmed_end) return Tail::EndNow;   // Friendly / Unknown: the first confirmed KO tick ends the match, as before
    if (done >= ko_tick + kTailTicks && tick_confirmed(done, base, ff)) return Tail::EndConfirmed;
    return now_ms - since_ms >= kTailMs ? Tail::EndUnconfirmed : Tail::Wait;
}

// What the game may upload after a ranked match ended. The owner's rule: the result the game reports to the ranking server comes from
// confirmed state, and a player whose opponent quits or drops before a confirmed KO gets the win.
// The cause of the end, from the glue's end text (every end of a running session goes through one of these texts):
//   MatchOver  "Match over: ..." (the confirmed tail, or the disconnect path's kept confirmed KO)
//   PeerLoss   "Opponent disconnected" (the session's liveness timeout, no Cancel from the peer within 300 ms) or "Connection lost" (3-4 PCs, a
//              second player gone). A desync or a failure on the other PC is NOT this: that PC sends its handshake Cancel first, so this PC
//              ends "match cancelled: ..." = Failure. "Left the lobby" after the room watch closed the link because the OTHER player left the
//              room is PeerLoss too (end_cause_room).
//   LocalQuit  "Match ended" (the quit key held, or the menus' match end) and "Left the lobby" (this PC left the room mid-fight): THIS player quit.
//   Failure    everything else: "Desync detected...", "Netplay session ended: ...", "Match ended: <reason>", "match cancelled: ...", "Opponent did not
//              reach the fight...".
enum class EndCause : uint8_t { MatchOver = 0, PeerLoss, LocalQuit, Failure };
inline EndCause end_cause(const char* t)
{
    if (!t) return EndCause::Failure;
    if (!std::strncmp(t, "Match over", 10)) return EndCause::MatchOver;
    if (!std::strcmp(t, "Opponent disconnected") || !std::strcmp(t, "Connection lost")) return EndCause::PeerLoss;
    if (!std::strcmp(t, "Match ended") || !std::strcmp(t, "Left the lobby")) return EndCause::LocalQuit;
    return EndCause::Failure;
}
// "Left the lobby" is also the text when the room watch closed the link because the OTHER player left the room (10 s away while running,
// before the session's own timeout): with peer_left (that close, or the room showing a member gone) it is a peer loss, not this player.
inline EndCause end_cause_room(EndCause c, const char* t, bool peer_left)
{
    return c == EndCause::LocalQuit && t && !std::strcmp(t, "Left the lobby") && peer_left ? EndCause::PeerLoss : c;
}
inline const char* end_cause_text(EndCause c)
{
    return c == EndCause::MatchOver ? "match over" : c == EndCause::PeerLoss ? "the other player's PC was lost" : c == EndCause::LocalQuit ? "this player quit" : "a failure (desync, refusal, session error)";
}
// A peer loss counts as the opponent QUITTING only when the game's own room shows a player gone: this PC is still in the link's room and it has
// fewer members than the link had players (room_left). A loss with everybody still in the room is a broken link between the PCs (both would
// claim the win), so it waits: kLeaveWaitMs for the room to show the leaver, else no result is sent.
//
//   Confirmed        MatchOver after the confirmed tail: allowed (a confirmed state, the same on both PCs).
//   ResultConfirmed  MatchOver without the tail (the other PC left after a confirmed KO, or no drain in 5 s): allowed, the winner is confirmed
//                    (a quit right after losing: the winner keeps the win).
//   OpponentQuit     PeerLoss and the room shows a player gone: allowed. The fight goes on on the game's own netcode with the opponent gone,
//                    and the game's own disconnect handling decides and uploads (the glue does not write a result itself).
//   PeerLossWait     PeerLoss, everybody still in the room: refused until the room shows the leaver or the gone PC reports it quit (then
//                    allowed, as OpponentQuit), at most kLeaveWaitMs. A Quit report already there at this end gives OpponentQuit at once.
//   MixedLoss        PeerLoss with a gone player on this PC's own team too, or teams not known on a 3-4 player link: refused, no release.
//   LocalQuit        this player quit: refused while in that room (no time limit; kNoRoomMs in no room): the quitter never uploads a win its
//                    predicted state may show. After a confirmed KO a quit is ResultConfirmed (end_kind's ko_confirmed).
//   Unconfirmed      Failure: refused while in that room, as LocalQuit (nobody quit; the state is not confirmed, after a desync not even the same).
//   Confirmed and ResultConfirmed are held a moment longer (kWatchMs at most) until the other PCs report their end: a failure there refuses.
//   NotTakenOver     the takeover never armed (the host's cancel, a peer that never connected): the game's own netcode played all of it: allowed.
// 2v2 (4 PCs): one player leaving is not an end (Mesh4::leave_policy GoOn: its fighter's input is neutral on every PC, the same frame): the
// match plays on to its confirmed KO, which the opposing pair normally wins, and every PC uploads that confirmed result. The leaver's own PC
// ends LocalQuit (refused). A second loss ends "Connection lost" = PeerLoss: the PCs still in the room get the win only if the room shows the
// leavers gone.
// ko_confirmed = a confirmed KO was already found (the confirmed tail running): the result is decided, so a quit (the quit key / the menus'
// end in the tail) or a peer loss after it is ResultConfirmed. A failure (a desync) after it stays Unconfirmed (no result).
// peers_quit = every PC that is gone sent its end report "Quit" for this match (it ended LocalQuit before a confirmed KO) over the link: the
// opponent quit, so the remaining PC gets the win, as when the room shows it gone.
// other_team = every gone player is on the other team from this PC (gone_other_team). A peer loss that took a player of this PC's own team
// too (2v2: one leaver on each team) is MixedLoss: refused, no release (both remaining PCs, on opposite teams, would claim the win).
enum class EndKind : uint8_t { Confirmed = 0, ResultConfirmed, OpponentQuit, PeerLossWait, LocalQuit, Unconfirmed, NotTakenOver, MixedLoss };
inline EndKind end_kind(EndCause c, bool tail_confirmed, bool taken_over, bool room_left, bool ko_confirmed = false, bool peers_quit = false, bool other_team = true)
{
    if (!taken_over) return EndKind::NotTakenOver;
    if (ko_confirmed && (c == EndCause::LocalQuit || c == EndCause::PeerLoss)) return EndKind::ResultConfirmed;
    switch (c) {
    case EndCause::MatchOver: return tail_confirmed ? EndKind::Confirmed : EndKind::ResultConfirmed;
    case EndCause::PeerLoss: return !other_team ? EndKind::MixedLoss : room_left || peers_quit ? EndKind::OpponentQuit : EndKind::PeerLossWait;
    case EndCause::LocalQuit: return EndKind::LocalQuit;
    default: return EndKind::Unconfirmed;
    }
}
// The room shows a player gone: this PC is in the link's room (st == 2: in a room) and it has fewer members than the players still expected in
// it (expected_players).
inline bool room_left(int st, uint64_t room_now, int members, uint64_t link_room, int expected)
{
    return st == 2 && link_room && room_now == link_room && members < expected;
}
// The players the room should still hold: the link's planned players less the ones the match already went on without (2v2:
// Mesh4::leave_policy GoOn), so a later cut link with nobody new gone is not read as "the opponent left".
inline int expected_players(int link_players, int gone_before)
{
    const int g = gone_before < 0 ? 0 : gone_before;
    return link_players - g < 1 ? 1 : link_players - g;
}
// The teams of the netplay slots (= room record index; the room record's team byte, 0 / 1; anything else = unknown, kTeamUnknown).
// True when every gone slot is on the other team from every slot of this PC. A 2-player link: true (the one other PC is the opponent).
// 3-4 players: no gone slot known, a team unknown, or a gone slot on this PC's team: false (nobody is credited from a guess about who left).
constexpr uint8_t kTeamUnknown = 0xFF;
inline bool gone_other_team(int link_players, uint8_t gone_slots, uint8_t local_slots, const uint8_t team[4])
{
    if (link_players <= 2) return true;
    gone_slots &= 0x0F; local_slots &= 0x0F;
    if (!gone_slots || !local_slots || (gone_slots & local_slots)) return false;
    uint8_t mine = kTeamUnknown;
    for (int s = 0; s < 4; s++) {
        if (!(local_slots & (1u << s))) continue;
        if (team[s] > 1 || (mine != kTeamUnknown && team[s] != mine)) return false;
        mine = team[s];
    }
    for (int s = 0; s < 4; s++)
        if ((gone_slots & (1u << s)) && (team[s] > 1 || team[s] == mine)) return false;
    return true;
}
// The peers (handshake roster ids, a bit per peer) whose Quit report releases this PC's peer loss: the owners of the gone slots (slot_owner[s] =
// peer id of slot s, 0xFF none); no slot gone (the "Left the lobby" path before the session's own timeout) = every remote.
inline uint8_t quit_needed(uint8_t gone_slots, const uint8_t slot_owner[4], uint8_t remotes)
{
    uint8_t need = 0;
    for (int s = 0; s < 4; s++)
        if ((gone_slots & (1u << s)) && slot_owner[s] < 8) need |= (uint8_t)(1u << slot_owner[s]);
    need &= remotes;
    return need ? need : remotes;
}
inline bool quit_by(uint8_t need, uint8_t quit) { return need && (quit & need) == need; }
inline bool refuse_after(const Policy& p, EndKind k)
{
    return p.refuse_scores && (k == EndKind::PeerLossWait || k == EndKind::LocalQuit || k == EndKind::Unconfirmed || k == EndKind::MixedLoss);
}
inline const char* end_kind_text(EndKind k)
{
    switch (k) {
    case EndKind::Confirmed: return "confirmed (the tail drained: the state handed back is confirmed, the same on both PCs): uploads allowed";
    case EndKind::ResultConfirmed: return "result confirmed (a confirmed KO; the other PC left or a player quit after it, or the tail did not drain in 5 s: the winner is confirmed, the state after the KO may not be): uploads allowed";
    case EndKind::OpponentQuit: return "the opponent left before the KO (the room shows a player gone): uploads allowed, the game's own disconnect result (the win)";
    case EndKind::PeerLossWait: return "the other PC was lost but the room still lists everybody: uploads refused until the room shows the leaver";
    case EndKind::LocalQuit: return "this player quit before the KO: uploads refused (no win for the quitter)";
    case EndKind::Unconfirmed: return "NOT confirmed (a desync, a refusal or a session failure; nobody quit): uploads refused";
    case EndKind::MixedLoss: return "players of BOTH teams are gone (or the teams are not known): nobody is credited from a guess about who left: uploads refused";
    default: return "not taken over (the game's own netcode played the whole fight): uploads allowed";
    }
}
// The refusal after a refused end. NO time limit while this PC is in that room (the fight goes on there on the game's own netcode from states
// that may differ, and its result scene may come minutes later); in no room it ends kNoRoomMs after this PC left the room (a brief room-view
// gap back into the room restarts that), and entering another room ends it at once (the game uploads from the result scene of the room it
// played in, or right after leaving it). PeerLossWait (wait_players > 0): released at once when the room shows a member gone (fewer than
// wait_players), within kLeaveWaitMs; after that it is an ordinary refusal. NOTE: a refused upload is DROPPED, so a release only helps if the
// game asks after it (a clean quit shows in the room before the session's disconnect timeout, so usually at the end already).
// PeerLossWait is also released, within kLeaveWaitMs, when every PC in quit_need (quit_needed) reported "Quit" for this refusal's match
// (quit_match): the opponent quit and stayed in the room. The caller passes the Quit mask its reports hold for quit_match.
constexpr uint64_t kNoRoomMs = 120000;
constexpr uint64_t kLeaveWaitMs = 30000;
struct AfterRefusal {
    uint64_t room = 0, noroom_since = 0, wait_until = 0; int wait_players = 0;
    uint8_t quit_need = 0; uint32_t quit_match = 0;
    bool on = false, noroom = false;
    bool released_by_leave = false;   // the last poll ended it because the room showed the leaver (one log line)
    bool released_by_quit = false;    // the last poll ended it because the gone PC(s) reported they quit (one log line)
    void start(uint64_t r, uint64_t now, int wait_for_leave_of = 0, uint8_t need_quit_of = 0, uint32_t match = 0)
    {
        room = r; on = true; noroom = false; noroom_since = 0;
        wait_players = wait_for_leave_of; wait_until = wait_for_leave_of > 0 ? now + kLeaveWaitMs : 0; released_by_leave = released_by_quit = false;
        quit_need = wait_for_leave_of > 0 ? need_quit_of : 0; quit_match = match;
    }
    void clear() { room = noroom_since = wait_until = 0; wait_players = 0; quit_need = 0; quit_match = 0; on = noroom = false; }
    // every poll: false (and cleared) once it is over. members: the room's member count now (room_now's); quit: the Quit reports held for quit_match.
    bool poll(uint64_t room_now, uint64_t now, int members = 99, uint8_t quit = 0)
    {
        released_by_leave = released_by_quit = false;
        if (!on) return false;
        if (wait_players > 0 && now < wait_until && room && room_now == room && members < wait_players) { released_by_leave = true; clear(); return false; }
        if (wait_players > 0 && now < wait_until && quit_by(quit_need, quit)) { released_by_quit = true; clear(); return false; }
        if (room && room_now == room) noroom = false;                          // in the link's room: no limit
        else if (room_now == 0) {                                              // no room: kNoRoomMs from leaving
            if (!noroom) { noroom = true; noroom_since = now; }
            else if (now - noroom_since >= kNoRoomMs) clear();
        } else clear();                                                        // another room: over for good
        return on;
    }
};

// ---- "confirmed" is not "checked" ---------------------------------------------------------------------------------------------------
// A PC whose tail drained stops running its session, so it compares no checksum after its end; another PC may still find a desync in the frames
// around the KO and end Unconfirmed. The rule (safe form): after an allowed ranked end (Confirmed or ResultConfirmed) score uploads stay HELD
// until every other PC still in the match reported its own end over the link (the end report, below): all clean = allowed; any failure (a
// desync, a session failure: that PC's own end was Unconfirmed) = refused as Unconfirmed (AfterRefusal); no report within kWatchMs (the other
// PC gone, its link closed) = allowed (no failure arrived before the sessions ended). A PC ends its tail at most kTailMs after its own KO, so
// kWatchMs covers the slower PC's tail. NOTE: an upload the game asks for INSIDE the hold is dropped: the game's result scene comes after the KO
// finish, normally later than the other PC's report (one round trip after its drain).
constexpr uint64_t kWatchMs = 6000;
// Quit = this PC's end was LocalQuit (this player quit before a confirmed KO: the quit key, the menus' end, left the room): it releases the other
// PC's PeerLossWait (AfterRefusal) and counts as a clean end for an allowed end's hold (watch_step: no failure there).
enum class Report : uint8_t { None = 0, Clean = 1, Failed = 2, Quit = 3 };
inline Report report_of(EndKind k) { return k == EndKind::Unconfirmed ? Report::Failed : k == EndKind::LocalQuit ? Report::Quit : Report::Clean; }
inline bool watch_after(const Policy& p, EndKind k) { return p.refuse_scores && (k == EndKind::Confirmed || k == EndKind::ResultConfirmed); }
enum class Watch : uint8_t { Wait = 0, Allow, AllowTimeout, Refuse };
// expect / clean / failed: masks of peer ids (the handshake roster slots) expected to report, reported clean, reported a failure
inline Watch watch_step(uint8_t expect, uint8_t clean, uint8_t failed, uint64_t now, uint64_t until)
{
    if (failed & expect) return Watch::Refuse;
    if ((clean & expect) == expect) return Watch::Allow;
    return now >= until ? Watch::AllowTimeout : Watch::Wait;
}
// The end report on the link's side channel: tag, the link's session id (u64 LE), the match number (u32 LE), the report (u8). Repeated
// kReportTx times (datagrams); duplicates are no-ops.
constexpr size_t kReportLen = 14;
constexpr int kReportTx = 5;
inline void encode_report(uint8_t tag, uint64_t session, uint32_t match, Report r, uint8_t* b)
{
    b[0] = tag;
    for (int i = 0; i < 8; i++) b[1 + i] = (uint8_t)(session >> (8 * i));
    for (int i = 0; i < 4; i++) b[9 + i] = (uint8_t)(match >> (8 * i));
    b[13] = (uint8_t)r;
}
inline bool decode_report(uint8_t tag, const uint8_t* b, size_t n, uint64_t* session, uint32_t* match, Report* r)
{
    if (n != kReportLen || b[0] != tag || b[13] < (uint8_t)Report::Clean || b[13] > (uint8_t)Report::Quit) return false;
    uint64_t s = 0; uint32_t m = 0;
    for (int i = 0; i < 8; i++) s |= (uint64_t)b[1 + i] << (8 * i);
    for (int i = 0; i < 4; i++) m |= (uint32_t)b[9 + i] << (8 * i);
    *session = s; *match = m; *r = (Report)b[13];
    return true;
}
// The reports received for one match (the network thread writes, the main thread reads, both under the network lock): a report of a NEWER
// match starts over; a straggler of an OLDER match is ignored (it must not wipe the current match's reports, a Failed one too).
struct Reports {
    bool any = false; uint32_t match = 0; uint8_t clean = 0, failed = 0, quit = 0;
    void got(uint32_t m, uint8_t peer, Report r)
    {
        if (peer >= 8) return;
        if (any && m < match) return;
        if (!any || m != match) { any = true; match = m; clean = failed = quit = 0; }
        const uint8_t bit = (uint8_t)(1u << peer);
        if (r == Report::Failed) failed |= bit; else if (r == Report::Clean) clean |= bit; else if (r == Report::Quit) quit |= bit;
    }
    uint8_t clean_of(uint32_t m) const { return any && m == match ? clean : 0; }
    uint8_t failed_of(uint32_t m) const { return any && m == match ? failed : 0; }
    uint8_t quit_of(uint32_t m) const { return any && m == match ? quit : 0; }
};

} // namespace JStars::Netplay::Ranked
