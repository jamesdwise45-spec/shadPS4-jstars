// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// ownership.h -- the after-match menu's seat contract and the "own pad drives own fighter" check, as pure code. Host-tested by
// tests/pick_drive_test.cpp and tests/pick_flow_test.cpp.
//   seats        the planned netplay seats: bit r = room record r = netplay slot r, (1 << total_players) - 1. Every session start (the one after
//                a Select character included) builds its fighter map with them; the menu opens on a link only when its players' battle slots
//                are exactly those seats.
//   predict_map  the fighter map the session start will build from a room image after the roster write (the fight builder's placement order,
//                then FighterMap::net_ports with the seats), so the glue can log it before the fight and the host tests can check that every
//                PC's own pad drives its own fighter after a Select character.
// Dropped in this port: the match-end rule (which end texts count as a normal end) depended on a file outside the owner's own code; the PS4
// glue decides "normal end" itself from the session's end event (KO / time-up agreed by every PC).
#pragma once
#include <cstdint>

#include "fighter_map.h"
#include "pick_rule.h"

namespace JStars::Netplay::Ownership {

// ---- seats ----
inline uint32_t plan_seats(int total_players) { return total_players >= 1 && total_players <= 4 ? (1u << total_players) - 1u : 0u; }
// The players' battle slots (room records) as a seat mask; 0 when one is out of range or two are the same.
inline uint32_t slot_seats(const uint8_t* slots, int n)
{
    uint32_t s = 0;
    if (!slots || n < 1 || n > 4) return 0;
    for (int i = 0; i < n; i++) { if (slots[i] > 3 || (s & (1u << slots[i]))) return 0; s |= 1u << slots[i]; }
    return s;
}
// The menu's link: n players, every one on a planned seat, every planned seat taken.
inline bool seats_ok(const uint8_t* slots, int n, int total_players) { return n == total_players && n >= 2 && slot_seats(slots, n) == plan_seats(total_players); }

// ---- the fighter map of the coming session ----
struct Map {
    FighterMap::MapErr err = FighterMap::MAP_MISSING;
    int8_t port[FighterMap::kRecCount] = { -1, -1, -1, -1 };   // net slot -> netplay slot (room record), as the session start fixes it
    int net_of_rec[4] = { -1, -1, -1, -1 };                     // the builder's net slot of each record (-1: a COM)
};
// The builder places one battle player per record (FighterMap::placement_net_slot: team 0, then team 1, each in record order; a COM gets none) with
// that record's member id; the session start then maps them against the room's human records and the seats (FighterMap::net_ports).
inline Map predict_map(const uint8_t img[PickRule::kRoomSize], uint32_t seats)
{
    Map m;
    uint8_t team[4], com[4]; uint16_t rmem[4];
    int32_t net[FighterMap::kPlayers]; uint16_t pmem[FighterMap::kPlayers];
    for (int r = 0; r < 4; r++) {
        const uint8_t* q = img + PickRule::kOffRecords + PickRule::kRecSize * (uint32_t)r;
        team[r] = q[PickRule::kRecTeam]; com[r] = q[PickRule::kRecCom] ? 1 : 0; rmem[r] = PickRule::be16(q + PickRule::kRecMember);
    }
    for (uint32_t i = 0; i < FighterMap::kPlayers; i++) { net[i] = -1; pmem[i] = 0; }
    for (int r = 0; r < 4; r++) { m.net_of_rec[r] = FighterMap::placement_net_slot(team, com, r); net[r] = m.net_of_rec[r]; pmem[r] = rmem[r]; }
    m.err = FighterMap::net_ports(net, pmem, rmem, com, seats, m.port);
    return m;
}
// This PC's pad (netplay slot self_slot) drives its own fighter: the map is ok and the fighter placed for its record takes its port.
inline bool own_ok(const Map& m, int self_slot)
{
    if (m.err != FighterMap::MAP_OK || self_slot < 0 || self_slot > 3) return false;
    const int n = m.net_of_rec[self_slot];
    return n >= 0 && m.port[n] == self_slot;
}

} // namespace JStars::Netplay::Ownership
