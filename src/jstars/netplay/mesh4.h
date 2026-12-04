// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// mesh4.h -- the game glue's rules for 2..4 humans in one online Friendly room, as pure code (rules only), so tests/mesh4_test.cpp runs them on
// the host. Everything here is gated by JSTARS_NETPLAY_MAX_PLAYERS (2..4, default 2): with 2 every rule returns the 2-player answer.
//   - pairing: how many netplay players an online room of `members` makes (link_players), and when an open link must be planned again (replan);
//   - the slot claim: this PC's battle slot is its room record index, found by this PC's room member id in the room's 4 fighter records
//     (member id, COM flag); room_claim says whether the records are settled (as many humans as members, packed in records 0..n-1);
//   - the leaver: a disconnect with 3-4 peers ends the match only when nobody else is left (leave_policy); its text;
//   - the takeover (FighterMap::take_human): netplay slot r = room record r for every human record of the room; the fighter's net slot is NOT r
//     once teams are split (the builder numbers team 0 first), so the pad take maps net slot -> record by member id (FighterMap::net_ports);
//   - the teams: the room's own, as the players chose them (nothing here writes them). After a Select character / Fight again the roster write
//     keeps them too (PickRule::ROOM: kept when a valid 2 + 2, else the nearest valid layout), for 2..4 players.
// Not ported: the mesh rendezvous factory of the earlier project (its network layer is not the owner's code); the PS4 mesh comes from netcore
// (one session id per link, a peer per PC; the claim below gives each PC its netplay slot).
#pragma once

#include <cstdint>
#include <cstdlib>
#include <string>

namespace JStars::Netplay::Mesh4 {

// JSTARS_NETPLAY_MAX_PLAYERS: 2..4, anything else (unset, 0, 5, text) is 2 = two players only.
inline int max_players(const char* setting)
{
    if (!setting || !*setting) return 2;
    const int v = std::atoi(setting);
    return v < 2 || v > 4 ? 2 : v;
}

// The netplay players of an online room of `members` (the game's own room) plus `bots` TEST bots (0 in play). 0 = no netplay link (the fight
// stays on the game's own netcode). max = max_players(). With max 2 and no bot: exactly 2 members. A room with more humans than the setting
// allows gets no link at all (a netplay mesh that leaves one human out cannot run).
inline int link_players(int members, int bots, int max)
{
    if (max < 2 || max > 4) max = 2;
    if (bots < 0) bots = 0;
    const int n = members + bots;
    if (members < (bots ? 1 : 2) || n < 2 || n > max) return 0;
    if (max == 2 && (bots || members != 2)) return members == 2 && !bots ? 2 : 0;
    return n;
}

// Between matches an open link of `planned` players whose room now makes `now` players (link_players, 0 = no link) is closed and opened again
// with the new count; during a running match nothing changes here (the session's disconnect handles a leaver, see leave_policy). Two players
// (max 2): never (the 2-player link closes only when the room is left or has fewer than 2 members).
inline bool replan(int planned, int now, bool running, int max)
{
    if (max <= 2 || running) return false;
    return now != planned;
}

// The room's fighter records as the glue reads them: member id (0 = COM / empty) and COM flag per record (from the M0 map).
struct RoomView {
    uint16_t member[4] = {0, 0, 0, 0};
    bool com[4] = {true, true, true, true};
};
inline uint8_t human_mask(const RoomView& r)
{
    uint8_t m = 0;
    for (int i = 0; i < 4; i++) if (!r.com[i] && r.member[i]) m |= (uint8_t)(1u << i);
    return m;
}
inline int popcount4(uint8_t m) { int n = 0; for (int i = 0; i < 4; i++) n += (m >> i) & 1; return n; }

// Ok: *slot = the record index (exact claim). Rank: *slot = kRankSlot + my member id (the host hands out slots in member-id order). Unknown:
// this PC's room member id is not readable yet.
enum class Claim { Ok, Rank, Unknown };
constexpr int kRankSlot = 0x100;
inline const char* claim_text(Claim c) { return c == Claim::Ok ? "the room record" : c == Claim::Rank ? "the member order" : "this player's room member id is not known yet"; }
// This PC's claim. humans = the room's human members (the room's member count). Netplay slots are 0..N-1.
// The records are exact only when they hold this PC and exactly `humans` humans packed in records 0..humans-1 (the last fight's placement of
// this same room). Otherwise (before the first fight they are all zero; after a leave they still show the leaver, or a gap 0/1/3) the claim is
// the member order: room member ids count up in join order and the host places humans in that order (owner record 0, first joiner record 1).
// After a leave the repacking is not known (to confirm with the M0 map): a wrong slot is caught at the session start (battle slot != netplay
// slot: refused with the reason on screen; the link is then planned again from the records that fight filled).
inline Claim room_claim(const RoomView& r, uint16_t my_member, int humans, int* slot)
{
    *slot = -1;
    if (!my_member) return Claim::Unknown;
    int mine = -1;
    for (int i = 0; i < 4; i++) if (!r.com[i] && r.member[i] == my_member) mine = i;
    const uint8_t m = human_mask(r);
    if (mine >= 0 && humans >= 1 && humans <= 4 && popcount4(m) == humans && m == (uint8_t)((1u << humans) - 1)) { *slot = mine; return Claim::Ok; }
    *slot = kRankSlot + my_member; return Claim::Rank;
}

// ---- the leaver ----
enum class Leave { EndMatch, GoOn };
// The session reported one slot disconnected. multi = 3-4 peers in the plan (and the setting allows them); connected = the remote peers whose
// slots are not all gone. The match goes on (the leaver's fighter gets the session's agreed neutral input on every PC) while someone else is
// still there. gone = the remote slots the session reported gone so far. A cut link between two pairs of PCs (A-D only) would make B and C drop
// BOTH A and D while A and D keep B and C, so the PCs would simulate different inputs: only ONE player gone in the whole match goes on; a second
// one ends the match on every PC that sees it ("Connection lost"), and each PC that ends drops out for the others, so the split never runs on.
inline Leave leave_policy(bool multi, unsigned connected, unsigned gone = 1) { return multi && connected >= 1 && gone == 1 ? Leave::GoOn : Leave::EndMatch; }
inline std::string left_text(int handle) { return "Player " + std::to_string(handle + 1) + " left"; }

// ---- a fight whose human count is not the plan's ----
// The on-screen line when a session is refused because the fight has `humans` human players and the link was planned for `planned` (max =
// max_players()). Starts with "Netplay off" (the glue shows it as it is). The fight itself goes on, on the game's own connection.
inline std::string count_text(int humans, int planned, int max)
{
    if (humans > max)
        return "Netplay off: this fight has " + std::to_string(humans) + " players and netplay is set to at most " + std::to_string(max) +
               " (JSTARS_NETPLAY_MAX_PLAYERS). The game's own connection is used.";
    return "Netplay off for this fight: it has " + std::to_string(humans) + " players, the netplay link was set up for " + std::to_string(planned) +
           ". It is set up again for " + std::to_string(humans) + " after this fight.";
}
// The fight's human records have a gap (e.g. records 0, 1 and 3 after a leave) or lie outside the plan's slots. Netplay slot s is room record s,
// so no netplay plan of these players can serve them until the game packs them into places 1..N again (it may, at the next fight setup).
inline std::string gap_text(uint8_t humans)
{
    std::string places;
    for (int i = 0; i < 4; i++) if (humans >> i & 1) places += (places.empty() ? "" : ", ") + std::to_string(i + 1);
    return "Netplay off for this fight: the players are in places " + (places.empty() ? std::string("-") : places) +
           " of the room, and netplay needs them in places 1 to N without a gap. The game's own connection is used.";
}

} // namespace JStars::Netplay::Mesh4
