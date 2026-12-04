// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/netplay/match_perf.h, the end-of-match summary: press -> shown and press -> remote ack, resim depths, hitches,
// the first frame shown after a replay, and the summary lines. A fake clock; no game, no network.
#include "../match_perf.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

using namespace JStars::Netplay;

static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static int count(const std::string& s, const std::string& w) { int n = 0; for (size_t i = s.find(w); i != std::string::npos; i = s.find(w, i + 1)) n++; return n; }

int main()
{
    // Dist: percentiles are 2 ms bucket tops, never above the max
    {
        Perf::Dist d;
        for (int i = 1; i <= 100; i++) d.add(i);
        CHECK(d.n == 100); CHECK(d.max == 100);
        CHECK(d.pct(50) == 50 || d.pct(50) == 52);
        CHECK(d.pct(90) >= 90 && d.pct(90) <= 92);
        CHECK(d.pct(100) == 100);
        Perf::Dist o; o.add(5000);
        CHECK(o.pct(50) == 5000);
        Perf::Dist e; CHECK(e.pct(90) == 0);
    }
    // hitches: only gaps above 50 ms between presented frames; replay iterations are no frame
    {
        Perf::Match m; double t = 0;
        for (int i = 0; i < 30; i++) { Perf::on_frame(m, t, true, 2); t += 33.3; }
        CHECK(m.hitch.n == 0); CHECK(m.frames == 30);
        t += 100;                                       // one 133 ms gap
        Perf::on_frame(m, t, true, 2);
        CHECK(m.hitch.n == 1); CHECK(m.hitch.max > 133 && m.hitch.max < 134);
        t += 10; Perf::on_frame(m, t, false, 2); t += 10; Perf::on_frame(m, t, false, 2);   // two replay ticks, not shown
        t += 40; Perf::on_frame(m, t, true, 2);       // 60 ms since the last shown frame
        CHECK(m.hitch.n == 2); CHECK(m.frames == 32);
        CHECK(m.at_delay[2] > 1000 && m.at_delay[3] == 0);
    }
    // resims: depth counts, 8+ bucket, and the first shown frame after the replay (back-to-back resims: from the first)
    {
        Perf::Match m; double t = 1000;
        Perf::on_frame(m, t, true);
        Perf::on_resim(m, t + 5, 3);
        Perf::on_frame(m, t + 20, false);             // replay tick
        Perf::on_resim(m, t + 25, 1);              // another before anything shown
        Perf::on_frame(m, t + 40, false);
        Perf::on_frame(m, t + 75, true);              // first shown: 70 ms after the first resim
        CHECK(m.shown.n == 1); CHECK(m.shown.max == 70);
        Perf::on_resim(m, t + 100, 12); Perf::on_resim(m, t + 200, 0);
        CHECK(m.resims == 3); CHECK(m.depth[2] == 1 && m.depth[0] == 1 && m.depth[7] == 1); CHECK(m.deepest == 12);
    }
    // input: press -> shown is the press until the frame after the first live Advance holding the press; press -> ack from the ack history
    {
        Perf::Match m; double t = 0;
        Perf::on_frame(m, t, true, 3);
        Perf::on_local(m, t + 1, 0x0000);
        Perf::on_local(m, t + 2, 0x0040);             // press X at 2 ms
        CHECK(m.waiting && m.presses == 1);
        Perf::on_local(m, t + 35, 0x0041);            // another button while one waits: not sampled
        CHECK(m.presses == 1);
        CHECK(Perf::wants_ack(m));
        Perf::on_ack(m, t + 33, 100);                 // the other PC acks up to frame 100 (before the press's frame)
        Perf::on_advance(m, 101, false, 0x0000);      // live frames without the press (input delay)
        Perf::on_advance(m, 102, true, 0x0040);       // a replay holding it does not count
        CHECK(m.press_frame == -1);
        Perf::on_ack(m, t + 66, 104);                 // the ack of frame 104 arrives at 66 ms: before this PC runs it
        Perf::on_advance(m, 104, false, 0x0040);      // frame 104 is the press's frame
        CHECK(m.press_frame == 104);
        CHECK(m.acked); CHECK(m.confirm.n == 1 && m.confirm.max == 64);   // 66 - 2: the ack seen before the frame was known still counts
        Perf::on_frame(m, t + 110, true, 3);
        CHECK(m.applied); CHECK(m.apply.n == 1 && m.apply.max == 108);
        CHECK(!m.waiting);
        // a later ack-after-shown press
        Perf::on_local(m, t + 200, 0x0001);           // 0x0041 -> 0x0001: nothing new
        CHECK(m.presses == 1);
        Perf::on_local(m, t + 233, 0x0000);
        Perf::on_local(m, t + 266, 0x0002);           // press at 266
        Perf::on_advance(m, 110, false, 0x0002);
        Perf::on_frame(m, t + 300, true, 3);
        CHECK(m.apply.n == 2 && m.apply.max == 108);
        Perf::on_ack(m, t + 320, 109); CHECK(m.confirm.n == 1);
        Perf::on_ack(m, t + 320, 109);                // the same ack again: one history entry
        CHECK(m.ack_n == 1);
        Perf::on_ack(m, t + 400, 111); CHECK(m.confirm.n == 2 && m.confirm.max == 134);
        CHECK(!Perf::wants_ack(m));
        // a press that never reaches a frame times out after 2 s and frees the sampler
        Perf::on_local(m, t + 500, 0x0000); Perf::on_local(m, t + 533, 0x0100);
        CHECK(m.waiting);
        Perf::on_frame(m, t + 2600, true, 3);
        CHECK(!m.waiting && m.timeouts == 1);
        Perf::on_local(m, t + 2633, 0x0000); Perf::on_local(m, t + 2666, 0x0200);
        CHECK(m.presses == 4 && m.waiting);
    }
    // press->shown: press, release, press inside the delay window. At delay 4 the first press (frame 21 + 4) is not sampled (the
    // sampler waits for an earlier one); the second, at the update after live frame 22, lands on frame 27. Frame 25 still holds the first press's button: not
    // the second press's frame. Taking frame 25 would show it ~66 ms early.
    {
        Perf::Match m; double t = 1000;
        for (int f = 0; f <= 20; f++) { Perf::on_advance(m, f, false, 0x0000); Perf::on_frame(m, t, true, 4); t += 33.3; }
        CHECK(m.last_live == 20);
        Perf::on_local(m, t, 0x0100, 4);                 // an earlier press that is still waiting (its own frame 25 later)
        CHECK(m.waiting && m.press_min == 25);
        m.waiting = false;                                 // say it was dropped: the sampler is free while its frame is still in the pipeline
        Perf::on_advance(m, 21, false, 0x0000); Perf::on_frame(m, t, true, 4); t += 33.3;
        Perf::on_local(m, t, 0x0000, 4);                 // released
        Perf::on_advance(m, 22, false, 0x0000); Perf::on_frame(m, t, true, 4); t += 33.3;
        const double press_t = t;
        Perf::on_local(m, t, 0x0100, 4);                 // pressed again: lands on 22 + 1 + 4 = 27
        CHECK(m.waiting && m.presses == 2 && m.press_min == 27);
        for (int f = 23; f <= 26; f++) {                   // 25 and 26 hold the first press's button (and a re-run of 27 does not count either)
            Perf::on_advance(m, f, false, f == 25 || f == 26 ? 0x0100 : 0x0000);
            if (f == 26) Perf::on_advance(m, 27, true, 0x0100);
            Perf::on_frame(m, t, true, 4); t += 33.3;
            CHECK(m.press_frame == -1 && !m.applied);
        }
        Perf::on_advance(m, 27, false, 0x0100);          // the second press's own frame
        CHECK(m.press_frame == 27);
        Perf::on_frame(m, t, true, 4);
        CHECK(m.applied && m.apply.n == 1);
        CHECK(std::abs(m.apply.max - 4 * 33.3) < 0.01);   // the 4-tick delay: shown 4 frames after the press 
        CHECK(std::abs(m.apply.max - (t - press_t)) < 0.01);
        // after a delay decrease (4 -> 1) the session drops new local inputs until the clock catches up: frames up to 27 are already filled at delay 4, so a
        // press at the update after live frame 23 with delay 1 (23 + 1 + 1 = 25) lands on 28, the next frame in sequence, not on 25
        Perf::Match d;
        for (int f = 0; f <= 22; f++) { Perf::on_advance(d, f, false, 0x0000); Perf::on_local(d, 0, 0x0000, 4); }
        CHECK(d.max_stamp == 27);   // the last on_local came after live frame 22: 22 + 1 + 4
        Perf::on_advance(d, 23, false, 0x0000);
        Perf::on_local(d, 0, 0x0400, 1);                  // pressed right after the decrease
        CHECK(d.waiting && d.press_min == 28);
        Perf::on_advance(d, 25, false, 0x0400);           // (25 holds the button from an earlier press: not this one)
        CHECK(d.press_frame == -1);
        Perf::on_advance(d, 28, false, 0x0400);
        CHECK(d.press_frame == 28);
        // the same frame sampled twice (an update with no advance): the second stamp is dropped by the session, so a press there lands one later
        Perf::Match e;
        Perf::on_advance(e, 10, false, 0x0000);
        Perf::on_local(e, 0, 0x0000, 2);                  // stamped 13
        Perf::on_local(e, 1, 0x0008, 2);                  // same frame: 13 is taken, the press lands on 14
        CHECK(e.press_min == 14);
        // delay 0 (and no live frame seen yet): the floor is the next frame, as before
        Perf::Match z;
        Perf::on_local(z, 0, 0x0001); CHECK(z.press_min == 0);
        Perf::on_advance(z, 5, false, 0x0001); CHECK(z.press_frame == 5);
    }
    // the summary: five [perf] lines, the connection named, no line when nothing was measured missing its fields
    {
        Perf::Match m; double t = 0;
        for (int i = 0; i < 100; i++) { Perf::on_frame(m, t, true, 2); t += 33.3; }
        Perf::on_resim(m, t, 4);
        const std::string s = Perf::lines(m, "relay", "lobby", "host", 3, 182.4);
        std::printf("%s", s.c_str());
        CHECK(count(s, "[perf] ") == 5); CHECK(count(s, "\n") == 5);
        CHECK(s.find("[perf] match 3: path relay, via lobby, host, 182.4 s, 100 frames shown") != std::string::npos);
        CHECK(s.find("depth 1:0 2:0 3:0 4:1 5:0") != std::string::npos);
        CHECK(s.find("delay 2:3s") != std::string::npos);
        CHECK(s.find("[perf] hitches: 0 gaps > 50 ms") != std::string::npos);
        const std::string u = Perf::lines(Perf::Match(), "", "direct IP", "join", 1, 0);
        CHECK(u.find("path unknown, via direct IP, join") != std::string::npos);
        CHECK(u.find("| delay -") != std::string::npos);
        size_t longest = 0, a = 0; for (size_t i = s.find('\n'); i != std::string::npos; a = i + 1, i = s.find('\n', a)) longest = std::max(longest, i - a);
        CHECK(longest < 200);
        CHECK(s.find(std::string("roll") + "back") == std::string::npos && s.find("[perf] resims: 1 |") != std::string::npos);   // the feature is called netplay in the logs
    }
    std::printf("match perf: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
