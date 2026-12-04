// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// fighter_map.h -- which pad drives which fighter in an online fight, as pure code (the rules part only; the game hooks are the PS4 glue's).
// Host-tested by tests/mesh4_test.cpp, tests/pick_drive_test.cpp, tests/pick_flow_test.cpp and tests/rules_1v1_test.cpp.
//
// The fight builder numbers the human fighters' net slots in PLACEMENT order (team-0 records first, then team-1, each in record order), while a
// PC's netplay slot is its room RECORD index. They differ when a lower record is on team 1, so the session start maps net slot s -> the netplay
// slot (record index) of the human whose fighter has it, matched by room member id, and the pad take uses that port for the whole session.
// The PS4 glue supplies: per battle player (up to kPlayers) its net slot (< 0 = COM) and room member id; per room record its member id and COM
// flag (the field mapping comes from the fight-state / menu map, M0).
#pragma once
#include <cstdint>

namespace JStars::Netplay::FighterMap {

constexpr uint32_t kRecCount = 4;   // room records = netplay slots
constexpr uint32_t kPlayers = 6;    // battle players the builder can place (fighters and partners/supports)

// One input sample per net slot per pad take: a slot must name one of the 4 records and gets at most one sample per call (`*seen`, a local of
// one call). `members` = the session's member count: slot < members + 1.
inline bool take_slot(int32_t slot, int32_t members, uint32_t* seen)
{
    if (slot < 0) return false;
    if (!(members + 1 > slot)) return false;
    if (slot >= (int32_t)kRecCount) return false;
    if (*seen & (1u << slot)) return false;
    *seen |= 1u << slot;
    return true;
}
// With the room's human records known (human_mask, bit i = record i), record r = netplay slot r for every human record, once per call. `slot`
// here is the PORT (the record net_ports found for the fighter's net slot). Counting members instead would drop slot 3 with 3 humans left in
// records 0, 1, 3; the glue refuses such a room before the fight anyway (Mesh4::room_claim), this keeps the take exact for the planned slots.
inline bool take_human(int32_t slot, uint8_t human_mask, uint32_t* seen)
{
    if (slot < 0 || slot >= (int32_t)kRecCount) return false;
    if (!(human_mask & (1u << slot))) return false;
    if (*seen & (1u << slot)) return false;
    *seen |= 1u << slot;
    return true;
}

// The builder's net slot of room record `rec` (team-0 records, then team-1, each in record order; a COM gets none). team[i] = the record's team
// (0 / 1; anything else is not placed), com[i] = the record is a COM. -1: rec is a COM or not placed.
inline int placement_net_slot(const uint8_t team[4], const uint8_t com[4], int rec)
{
    if (rec < 0 || rec > 3 || com[rec] || team[rec] > 1) return -1;
    int n = 0;
    for (int t = 0; t <= 1; t++)
        for (int i = 0; i < 4; i++) {
            if (team[i] != t || com[i]) continue;
            if (i == rec) return n;
            n++;
        }
    return -1;
}
// port[s] = the room record (= netplay slot) of the human whose battle player has net slot s, matched by member id (human records only);
// -1 = no player has s. The room's human records and the mapped fighters must cover EXACTLY the planned seats (`seats`, bit r = record r is
// played by a human of this session: (1 << total_players) - 1). Refused:
//   MAP_SLOT       a net slot outside 0..3 or used by two fighters;
//   MAP_MEMBER     a fighter whose member id is in no human record (a stale fighter: its player left the room), or in two records;
//   MAP_RECORD     two fighters on one record;
//   MAP_EXTRA      a human record outside the seats (an extra or stale room member), or a fighter on one;
//   MAP_MISSING    a planned seat with no human record, or whose record no fighter is mapped to (a missing member or fighter).
// A record with member id 0 is empty, a COM record is never a human.
enum MapErr { MAP_OK = 0, MAP_SLOT, MAP_MEMBER, MAP_RECORD, MAP_EXTRA, MAP_MISSING };
inline const char* map_err_text(MapErr e)
{
    switch (e) {
    case MAP_OK: return "ok";
    case MAP_SLOT: return "a fighter net slot is out of range or used twice";
    case MAP_MEMBER: return "a fighter's member is in no human room record (stale) or in two";
    case MAP_RECORD: return "two fighters belong to one room record";
    case MAP_EXTRA: return "a human room record or fighter is outside the planned netplay seats (extra or stale member)";
    case MAP_MISSING: return "a planned netplay seat has no human room record or no fighter (missing member)";
    }
    return "?";
}
inline MapErr net_ports(const int32_t net[kPlayers], const uint16_t pmember[kPlayers], const uint16_t rmember[4], const uint8_t rcom[4], uint32_t seats,
                        int8_t port[kRecCount])
{
    for (uint32_t s = 0; s < kRecCount; s++) port[s] = -1;
    seats &= 0xFu;
    uint32_t used = 0, humans = 0;
    for (int r = 0; r < 4; r++) if (!rcom[r] && rmember[r]) humans |= 1u << r;
    if (humans & ~seats) return MAP_EXTRA;
    for (uint32_t i = 0; i < kPlayers; i++) {
        const int32_t s = net[i];
        if (s < 0) continue;
        if (s >= (int32_t)kRecCount || port[s] >= 0) return MAP_SLOT;
        int rec = -1;
        for (int r = 0; r < 4; r++) {
            if (!(humans & (1u << r)) || rmember[r] != pmember[i]) continue;
            if (rec >= 0) return MAP_MEMBER;
            rec = r;
        }
        if (rec < 0) return MAP_MEMBER;
        if (used & (1u << rec)) return MAP_RECORD;
        used |= 1u << rec;
        port[s] = (int8_t)rec;
    }
    if (used & ~seats) return MAP_EXTRA;
    if ((humans & seats) != seats || (used & seats) != seats) return MAP_MISSING;
    return MAP_OK;
}
// The session-start test for every room kind: this PC's own fighter (battle player `me`) must have a net slot whose mapped netplay slot is this
// PC's own (local_slot), so its own pad drives its own fighter.
inline bool own_pad_ok(const int8_t port[kRecCount], const int32_t net[kPlayers], int32_t me, int local_slot)
{
    const int32_t me_net = me >= 0 && me < (int32_t)kPlayers ? net[me] : -1;
    const int me_port = me_net >= 0 && me_net < (int32_t)kRecCount ? port[me_net] : -1;
    return me_port >= 0 && me_port == local_slot;
}

} // namespace JStars::Netplay::FighterMap
