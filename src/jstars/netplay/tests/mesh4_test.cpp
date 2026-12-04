// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// mesh4_test.cpp -- host test of src/jstars/netplay/mesh4.h, the 2-4 player rules: the player-count setting and pairing, the re-plan
// between matches, the slot claim (room records or member order), the leaver, the count and gap texts, and the fighter map's
// human-record takeover. No game, no GPU, no sockets.
#include "../mesh4.h"
#include "../fighter_map.h"

#include <cstdio>
#include <cstring>
#include <string>

using namespace JStars::Netplay;
static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main()
{
    // ---- pairing: JSTARS_NETPLAY_MAX_PLAYERS ----
    CHECK(Mesh4::max_players(nullptr) == 2 && Mesh4::max_players("") == 2 && Mesh4::max_players("4") == 4 && Mesh4::max_players("3") == 3);
    CHECK(Mesh4::max_players("5") == 2 && Mesh4::max_players("1") == 2 && Mesh4::max_players("x") == 2 && Mesh4::max_players("0") == 2);
    // default 2: exactly 2 members, as before; 3-4 members get no link (no 2-player takeover of a bigger fight)
    for (int m = 0; m <= 5; m++) CHECK(Mesh4::link_players(m, 0, 2) == (m == 2 ? 2 : 0));
    CHECK(Mesh4::link_players(2, 1, 2) == 0);   // a bot never widens a 2-player setting
    // 4: 2..4 members; more than the setting allows: none
    CHECK(Mesh4::link_players(2, 0, 4) == 2 && Mesh4::link_players(3, 0, 4) == 3 && Mesh4::link_players(4, 0, 4) == 4 && Mesh4::link_players(1, 0, 4) == 0);
    CHECK(Mesh4::link_players(4, 0, 3) == 0 && Mesh4::link_players(3, 0, 3) == 3 && Mesh4::link_players(2, 2, 4) == 4 && Mesh4::link_players(3, 2, 4) == 0);
    // re-plan: only with 3-4 allowed, only outside a running match, only when the count changed (a join before the fight, a leaver between matches)
    CHECK(!Mesh4::replan(2, 3, false, 2) && !Mesh4::replan(2, 0, false, 2));
    CHECK(Mesh4::replan(2, 3, false, 4) && Mesh4::replan(4, 3, false, 4) && Mesh4::replan(3, 2, false, 4) && Mesh4::replan(2, 0, false, 4));
    CHECK(!Mesh4::replan(4, 3, true, 4) && !Mesh4::replan(4, 4, false, 4));

    // ---- the slot claim: the room records when they are exact, else the member order (a rank claim) ----
    { Mesh4::RoomView r; int s = 9; const int R = Mesh4::kRankSlot;
      CHECK(Mesh4::room_claim(r, 0, 3, &s) == Mesh4::Claim::Unknown && s == -1);            // my member id not read yet
      CHECK(Mesh4::room_claim(r, 2, 2, &s) == Mesh4::Claim::Rank && s == R + 2);            // records still empty (before the first fight)
      r.member[0] = 1; r.com[0] = false; r.member[1] = 2; r.com[1] = false; r.member[2] = 3; r.com[2] = false;
      CHECK(Mesh4::room_claim(r, 3, 3, &s) == Mesh4::Claim::Ok && s == 2);                  // exact: 3 humans packed, mine in record 2
      CHECK(Mesh4::room_claim(r, 2, 4, &s) == Mesh4::Claim::Rank && s == R + 2);            // a 4th member is in the room, not in the records yet
      r.member[3] = 4; r.com[3] = false;
      CHECK(Mesh4::room_claim(r, 4, 4, &s) == Mesh4::Claim::Ok && s == 3 && Mesh4::human_mask(r) == 0xF);
      CHECK(Mesh4::room_claim(r, 4, 3, &s) == Mesh4::Claim::Rank && s == R + 4);            // 4 -> 3: the last fight's records still hold the leaver
      r.com[2] = true; r.member[2] = 0;                                                     // records 0, 1, 3 (a gap): never Gap forever, the member order
      CHECK(Mesh4::room_claim(r, 4, 3, &s) == Mesh4::Claim::Rank && s == R + 4 && Mesh4::human_mask(r) == 0xB);
      CHECK(std::strlen(Mesh4::claim_text(Mesh4::Claim::Rank)) > 0); }
    // (the earlier project's mesh runs over real sockets, the same-house address check and the room record of a 3-4 player mesh are not
    // part of this port: they test its mesh factory and room-server records)

    // ---- the leaver ----
    CHECK(Mesh4::leave_policy(true, 2) == Mesh4::Leave::GoOn && Mesh4::leave_policy(true, 1) == Mesh4::Leave::GoOn);
    CHECK(Mesh4::leave_policy(true, 0) == Mesh4::Leave::EndMatch && Mesh4::leave_policy(false, 1) == Mesh4::Leave::EndMatch && Mesh4::leave_policy(false, 0) == Mesh4::Leave::EndMatch);
    CHECK(Mesh4::leave_policy(true, 2, 1) == Mesh4::Leave::GoOn && Mesh4::leave_policy(true, 1, 2) == Mesh4::Leave::EndMatch && Mesh4::leave_policy(true, 2, 2) == Mesh4::Leave::EndMatch);   // a second player gone (or a cut link): end
    CHECK(Mesh4::left_text(2) == "Player 3 left" && Mesh4::left_text(0) == "Player 1 left");
    // after the leaver, between matches: 3 humans left of 4 re-plan to 3; 2 left fall back to the 2-player path
    CHECK(Mesh4::replan(4, Mesh4::link_players(3, 0, 4), false, 4) && Mesh4::link_players(3, 0, 4) == 3 && Mesh4::link_players(2, 0, 4) == 2);

    // ---- friends: a link opened at 2 members, then a 3rd joined; the fight had 3 human records ----
    // with 4 allowed the room is planned again for 3 between fights; with 2 the 2-player link closes and the room of 3 gets none (until it is 2 again)
    CHECK(Mesh4::replan(2, Mesh4::link_players(3, 0, 4), false, 4) && Mesh4::link_players(3, 0, 4) == 3);
    CHECK(Mesh4::link_players(3, 0, 2) == 0 && Mesh4::link_players(2, 0, 2) == 2);
    { Mesh4::RoomView rv; rv.member[0] = 1; rv.member[1] = 2; rv.member[2] = 3; rv.member[3] = 0; rv.com[0] = rv.com[1] = rv.com[2] = false; rv.com[3] = true;   // the bundle's records
      CHECK(Mesh4::human_mask(rv) == 0x7 && Mesh4::popcount4(Mesh4::human_mask(rv)) == 3); }
    CHECK(Mesh4::count_text(3, 2, 4) == "Netplay off for this fight: it has 3 players, the netplay link was set up for 2. It is set up again for 3 after this fight.");
    CHECK(Mesh4::count_text(3, 2, 2).rfind("Netplay off: this fight has 3 players and netplay is set to at most 2", 0) == 0);
    CHECK(Mesh4::count_text(4, 3, 4).rfind("Netplay off for this fight: it has 4 players", 0) == 0);
    // a gap in the records (0, 1, 3 after a leave) is refused with a plain line (and re-planned after the fight, never the 5-bad-matches give-up)
    { Mesh4::RoomView rv; rv.member[0] = 1; rv.member[1] = 2; rv.member[3] = 4; rv.com[0] = rv.com[1] = rv.com[3] = false;
      const uint8_t hm = Mesh4::human_mask(rv);
      CHECK(hm == 0xB && (hm & ~((1u << 3) - 1u)) != 0);
      CHECK(Mesh4::gap_text(hm) == "Netplay off for this fight: the players are in places 1, 2, 4 of the room, and netplay needs them in places 1 to N without a gap. "
                                  "The game's own connection is used."); }

    // ---- the takeover: battle slot s = netplay slot s for every human record ----
    { uint32_t seen = 0;
      CHECK(FighterMap::take_human(0, 0xF, &seen) && FighterMap::take_human(3, 0xF, &seen) && !FighterMap::take_human(3, 0xF, &seen) && !FighterMap::take_human(4, 0xF, &seen) && !FighterMap::take_human(-1, 0xF, &seen));
      seen = 0; CHECK(FighterMap::take_human(3, 0xB, &seen) && !FighterMap::take_human(2, 0xB, &seen));   // records 0, 1, 3: the native rule would drop slot 3
      seen = 0; CHECK(!FighterMap::take_slot(3, 2, &seen)); }

    std::printf("mesh4_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
