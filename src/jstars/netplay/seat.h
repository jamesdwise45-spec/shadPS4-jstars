// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// seat.h -- the netplay slots of a ranked 3-4 player link follow the places the game's fight builder really gave the players, agreed by every
// PC before the session starts (JSTARS_NETPLAY_RANKED=1 only). Pure code (no game memory, no network) so tests/seat_test.cpp runs it on the host;
// the glue applies it.
//
// Why: a ranked room's fighter records are empty before its first fight, so the link is planned by the member order (Mesh4::room_claim Rank:
// members 1, 2, 3, 4 = netplay slots 0, 1, 2, 3). A ranked battle room made of two pair rooms seats the players by pair: the builder wrote, for
// example, records 1/4/2/3 (member 1 in place 1, member 4 in place 2, ...), so three of four PCs would refuse the session ("battle slot (X) is not
// the netplay slot (Y)"), and ranked plays one fight per room: netplay would never run in 2 vs 2. No seating rule is guessed here: the slots come
// from the records the builder wrote for THIS fight.
//
// The agreement (every ranked PC of a 3-4 player link; Friendly rooms and every 2-player link never):
//   1. Once the builder filled the records (exact: as many humans as players, packed in places 1..N, read twice alike), each PC reports its seat
//      to every other PC: its room member id, its netplay slot in the plan and its place in the records (encode / decode, repeated: datagrams).
//   2. At the session start each PC waits (bounded, kWaitMs) for the seat of every netplay slot of the plan, its own included, and decides
//      (decide) on the reports alone, checked against its own records: each sender must report the slot the plan gives it, the places must be a
//      permutation of 1..N, and every report must match this PC's records. Every PC decides on the same reports (each sender sends one fixed
//      seat per match), so every PC that agrees computes the same map; any PC that cannot agree refuses, its handshake Cancel ends the match on
//      the others, and the game's own netcode plays. On a ranked link the takeover arms only once every PC's session is connected, so a
//      refusing PC never runs a half plan.
//   3. Agreed: netplay slot s becomes place map.to[s] on every PC (apply), so netplay slot = room record = battle slot again. No sync rule changes.
#pragma once
#include "mesh4.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace JStars::Netplay::SeatRule {

// The agreement runs only on a ranked link (JSTARS_NETPLAY_RANKED=1 gave the room the ranked rules) of 3 or 4 players.
inline bool applies(bool ranked_link, int players) { return ranked_link && players >= 3 && players <= 4; }

constexpr uint32_t kWaitMs = 3000;      // the session start waits at most this long for the other PCs' seats (the game thread holds at the fight start)
constexpr uint64_t kTxEveryMs = 150;    // a seat is repeated this often ...
constexpr uint64_t kTxForMs = 30000;    // ... for this long after it was first sent (a slower PC may still be loading)

// One PC's seat: its room member id, the netplay slot the plan gave it, its place (record index 0..3) in the builder's records.
struct Seat { uint16_t member = 0; uint8_t plan_slot = 0xFF, record = 0xFF; };
inline bool operator==(const Seat& a, const Seat& b) { return a.member == b.member && a.plan_slot == b.plan_slot && a.record == b.record; }

// Wire, on the link's side channel (the first byte is the tag): tag 'T', the link's session id (u64 LE), the match number (u32 LE), member
// (u16 LE), plan slot (u8), record (u8).
constexpr uint8_t kTag = 'T';
constexpr size_t kLen = 17;
inline void encode(uint64_t session, uint32_t match, const Seat& s, uint8_t* b)
{
    b[0] = kTag;
    for (int i = 0; i < 8; i++) b[1 + i] = (uint8_t)(session >> (8 * i));
    for (int i = 0; i < 4; i++) b[9 + i] = (uint8_t)(match >> (8 * i));
    b[13] = (uint8_t)s.member; b[14] = (uint8_t)(s.member >> 8); b[15] = s.plan_slot; b[16] = s.record;
}
inline bool decode(const uint8_t* b, size_t n, uint64_t* session, uint32_t* match, Seat* s)
{
    if (n != kLen || b[0] != kTag) return false;
    uint64_t sid = 0; uint32_t m = 0;
    for (int i = 0; i < 8; i++) sid |= (uint64_t)b[1 + i] << (8 * i);
    for (int i = 0; i < 4; i++) m |= (uint32_t)b[9 + i] << (8 * i);
    Seat x; x.member = (uint16_t)(b[13] | (b[14] << 8)); x.plan_slot = b[15]; x.record = b[16];
    if (!x.member || x.plan_slot > 3 || x.record > 3) return false;
    *session = sid; *match = m; *s = x;
    return true;
}

// "1/4/2/3": the member id of each record (0 = COM or empty), as the logs print them.
inline std::string records_text(const Mesh4::RoomView& r)
{
    std::string s;
    for (int i = 0; i < 4; i++) s += (i ? "/" : "") + std::to_string(!r.com[i] ? (unsigned)r.member[i] : 0u);
    return s;
}

// This PC's seat from its records. Ok: *out filled. NotReady: the records are not exact yet (before the builder ran they are all zero; a gap, a COM or a
// different number of humans than the plan's players). NotMine: exact, but this PC's member id is in none of them.
enum class Own : uint8_t { Ok, NotReady, NotMine };
inline const char* own_text(Own o) { return o == Own::Ok ? "ok" : o == Own::NotReady ? "the builder's records are not exact yet" : "this player's member id is not in the builder's records"; }
inline Own own_seat(const Mesh4::RoomView& r, uint16_t me, int players, uint8_t plan_slot, Seat* out)
{
    if (!me || players < 3 || players > 4 || plan_slot >= players) return Own::NotReady;
    if (Mesh4::human_mask(r) != (uint8_t)((1u << players) - 1u)) return Own::NotReady;
    for (int i = 0; i < players; i++)
        if (r.member[i] == me) { out->member = me; out->plan_slot = plan_slot; out->record = (uint8_t)i; return Own::Ok; }
    return Own::NotMine;
}

// The seats of one match, by netplay slot of the plan. got(): sender_slot = the slot the plan gives the sender (-1: a sender the plan does not know).
// A sender that reports another slot than its own, or two different seats for one slot, is a clash: decide() refuses.
struct Seats {
    Seat s[4];
    uint8_t have = 0;
    bool clash = false;
    std::string clash_text;
    // true: a new seat (to be logged); false: a repeat, or a clash
    bool got(int sender_slot, const Seat& x)
    {
        if (sender_slot < 0 || sender_slot > 3 || x.plan_slot != sender_slot) {
            if (!clash) clash_text = "a PC in netplay slot " + std::to_string(sender_slot) + " reported the seat of slot " + std::to_string((int)x.plan_slot);
            clash = true; return false;
        }
        const uint8_t bit = (uint8_t)(1u << sender_slot);
        if (have & bit) {
            if (!(s[sender_slot] == x)) { if (!clash) clash_text = "the PC in netplay slot " + std::to_string(sender_slot) + " reported two different seats"; clash = true; }
            return false;
        }
        s[sender_slot] = x; have |= bit; return true;
    }
};

// The agreed map: netplay slot s of the plan -> place to[s] (= the new netplay slot, = room record = battle slot).
struct Map {
    uint8_t to[4] = {0, 1, 2, 3};
    bool identity(int players) const { for (int i = 0; i < players && i < 4; i++) if (to[i] != i) return false; return true; }
};
inline std::string map_text(const Map& m, int players, const Seats& ss)
{
    std::string t;
    for (int i = 0; i < players && i < 4; i++)
        t += (i ? ", " : "") + std::string("slot ") + std::to_string(i) + " -> " + std::to_string((int)m.to[i]) + " (member " + std::to_string((unsigned)ss.s[i].member) + ")";
    return t;
}
// "0, 2": the plan's netplay slots in `players` without a seat yet
inline std::string missing_text(uint8_t have, int players)
{
    std::string t;
    for (int i = 0; i < players && i < 4; i++) if (!(have >> i & 1)) t += (t.empty() ? "" : ", ") + std::to_string(i);
    return t.empty() ? std::string("-") : t;
}

enum class Verdict : uint8_t { Agreed, Wait, Refuse };
// On the seats so far and this PC's own records (r). Wait: a slot has no seat yet. Refuse: *why says what does not agree.
inline Verdict decide(const Seats& ss, int players, const Mesh4::RoomView& r, Map* m, std::string* why)
{
    why->clear();
    if (players < 3 || players > 4) { *why = "the link has " + std::to_string(players) + " players (the seat agreement is for 3-4)"; return Verdict::Refuse; }
    if (ss.clash) { *why = ss.clash_text; return Verdict::Refuse; }
    const uint8_t need = (uint8_t)((1u << players) - 1u);
    if (ss.have & (uint8_t)~need) { *why = "a seat came for a netplay slot outside the plan"; return Verdict::Refuse; }
    if ((ss.have & need) != need) return Verdict::Wait;
    Map out; uint8_t places = 0;
    for (int i = 0; i < players; i++) {
        const Seat& x = ss.s[i];
        if (x.record >= players) { *why = "the PC in netplay slot " + std::to_string(i) + " is in place " + std::to_string(x.record + 1) + ", outside places 1 to " + std::to_string(players); return Verdict::Refuse; }
        if (places >> x.record & 1) { *why = "two PCs report place " + std::to_string(x.record + 1); return Verdict::Refuse; }
        for (int j = 0; j < i; j++)
            if (ss.s[j].member == x.member) { *why = "two PCs report member " + std::to_string((unsigned)x.member); return Verdict::Refuse; }
        const unsigned here = !r.com[x.record] ? (unsigned)r.member[x.record] : 0u;
        if (here != x.member) {
            *why = "the PC in netplay slot " + std::to_string(i) + " says place " + std::to_string(x.record + 1) + " is member " + std::to_string((unsigned)x.member) +
                   ", this PC's records show " + (here ? "member " + std::to_string(here) : std::string("no player")) + " (records " + records_text(r) + ")";
            return Verdict::Refuse;
        }
        places |= (uint8_t)(1u << x.record);
        out.to[i] = x.record;
    }
    *m = out;
    return Verdict::Agreed;
}

// Applies an agreed map to a session plan (any plan type with total_players, local_first / local_count, remotes[].first_slot / count): every peer
// owns one slot in a 3-4 player link; anything else is left as it is (false). The peer ids (the handshake roster) do not change, only the netplay
// slots.
template <class Plan>
inline bool apply(Plan& p, const Map& m)
{
    if (p.local_count != 1 || p.total_players < 3 || p.total_players > 4 || p.local_first >= p.total_players) return false;
    for (const auto& r : p.remotes) if (r.count != 1 || r.first_slot >= p.total_players) return false;
    p.local_first = m.to[p.local_first];
    for (auto& r : p.remotes) r.first_slot = m.to[r.first_slot];
    return true;
}

// The on-screen lines. Both start with "Netplay off" (the glue shows such a line as it is).
inline std::string refuse_text(const std::string& why)
{
    return "Netplay off for this ranked fight: the PCs did not agree on the players' places (" + why + "). The game's own netcode plays it.";
}
inline std::string wait_text(uint8_t have, int players)
{
    return "Netplay off for this ranked fight: no seat from the PC(s) in netplay slot(s) " + missing_text(have, players) + " within " +
           std::to_string(kWaitMs / 1000) + " s. The game's own netcode plays it.";
}

} // namespace JStars::Netplay::SeatRule
