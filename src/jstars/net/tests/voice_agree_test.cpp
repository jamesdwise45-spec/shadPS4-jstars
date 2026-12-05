// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// voice_agree_test.cpp -- voice-line end agreement (voice_agree.h): two copies whose sound players
// end on different frames give the game the end on the same frame; crossing ends, rewinds, an end
// one copy never sees (timeout), the switch.

#include <functional>
#include <map>
#include <vector>

#include "jstars/net/voice_agree.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;

namespace {

// Real CRI status of player `id` on one copy at frame f.
using RealFn = std::function<uint32_t(uint64_t id, int64_t f)>;

struct Result {
    std::vector<std::map<uint64_t, uint32_t>> seen[2]; // per copy, per frame: status the game saw
};

// Lockstep with input delay `delay`: frame f's inputs carry each copy's aux published at f - delay.
// The game reads every player once per frame after OnFrame.
Result Run(int64_t frames, int delay, const std::vector<uint64_t>& ids, RealFn real0, RealFn real1,
           Voice::Agree* out0 = nullptr, Voice::Agree* out1 = nullptr) {
    Voice::Agree a[2];
    std::vector<uint8_t> pub[2];
    Result r;
    const RealFn real[2] = {real0, real1};
    for (int64_t f = 0; f < frames; ++f) {
        for (int c = 0; c < 2; ++c) {
            pub[c].push_back(a[c].LocalAux());
        }
        const uint8_t aux0 = f >= delay ? pub[0][size_t(f - delay)] : 0;
        const uint8_t aux1 = f >= delay ? pub[1][size_t(f - delay)] : 0;
        for (int c = 0; c < 2; ++c) {
            a[c].OnFrame(f, aux0, aux1, c);
            std::map<uint64_t, uint32_t> m;
            for (const uint64_t id : ids) {
                m[id] = a[c].OnStatus(id, real[c](id, f));
            }
            r.seen[c].push_back(m);
        }
    }
    if (out0) *out0 = a[0];
    if (out1) *out1 = a[1];
    return r;
}

// Status timeline: PLAYING (2) from `play`, PLAYEND (3) from `end`, STOP (0) before `play`.
uint32_t Line(int64_t f, int64_t play, int64_t end) {
    return f < play ? 0 : (f < end ? 2 : 3);
}

int64_t FirstFrame(const Result& r, int c, uint64_t id, uint32_t status) {
    for (size_t f = 0; f < r.seen[c].size(); ++f) {
        if (r.seen[c][f].at(id) == status) return int64_t(f);
    }
    return -1;
}

bool SameView(const Result& r) {
    return r.seen[0] == r.seen[1];
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);

    { // switch
        CHECK(!Voice::ParseOn(nullptr, nullptr), "no netplay: off");
        CHECK(!Voice::ParseOn("0", nullptr), "JSTARS_NETPLAY=0: off");
        CHECK(Voice::ParseOn("host", nullptr) && Voice::ParseOn("join:X", nullptr), "netplay: on");
        CHECK(!Voice::ParseOn("host", "0"), "JSTARS_NETPLAY_DET_VOICE=0: off");
    }

    { // one line ends 2 frames apart: both copies' game sees the end on the same frame, after both saw it
        const uint64_t id = 0x20f423c80;
        const auto r = Run(
            200, 2, {id}, [](uint64_t, int64_t f) { return Line(f, 10, 100); },
            [](uint64_t, int64_t f) { return Line(f, 10, 102); });
        CHECK(SameView(r), "both copies' game sees the same status every frame");
        const int64_t at = FirstFrame(r, 0, id, 3);
        CHECK(at >= 102 + 2, "end visible only after both saw it plus the input delay (frame %lld)", (long long)at);
        CHECK(at <= 102 + 2 + 2, "and not much later (frame %lld)", (long long)at);
        CHECK(FirstFrame(r, 0, id, 2) == 10, "PLAYING passes at once (frame %lld)",
              (long long)FirstFrame(r, 0, id, 2));
    }

    { // PLAYEND then STOP (the game's stop), each a few frames apart between the copies
        const uint64_t id = 77;
        const auto r = Run(
            300, 2, {id},
            [](uint64_t, int64_t f) { return f < 10 ? 0u : f < 100 ? 2u : f < 140 ? 3u : 0u; },
            [](uint64_t, int64_t f) { return f < 10 ? 0u : f < 103 ? 2u : f < 141 ? 3u : 0u; });
        CHECK(SameView(r), "PLAYEND and STOP: same status on both copies every frame");
        CHECK(r.seen[0][299].at(id) == 0, "ends at STOP");
    }

    { // crossing: copy 0 sees X end before Y, copy 1 sees Y before X
        const uint64_t x = 1001, y = 2002;
        auto r0 = [=](uint64_t id, int64_t f) { return Line(f, 5, id == x ? 50 : 52); };
        auto r1 = [=](uint64_t id, int64_t f) { return Line(f, 5, id == x ? 53 : 51); };
        const auto r = Run(200, 2, {x, y}, r0, r1);
        CHECK(SameView(r), "crossing ends: same status on both copies every frame");
        CHECK(FirstFrame(r, 0, x, 3) >= 0 && FirstFrame(r, 0, y, 3) >= 0, "both ends released");
    }

    { // many lines on 6 players with random offsets: never a different view
        std::vector<uint64_t> ids = {11, 22, 33, 44, 55, 66};
        auto mk = [](int salt) {
            return [salt](uint64_t id, int64_t f) {
                const int64_t period = 90 + int64_t(id % 7) * 5;
                const int64_t ph = f % period;
                const int64_t jitter = int64_t((id * 31 + uint64_t(f / period) * 17 + uint64_t(salt) * 13) % 4);
                return ph < 5 ? 0u : (ph < 60 + jitter ? 2u : 3u);
            };
        };
        Voice::Agree a0, a1;
        const auto r = Run(5000, 2, ids, mk(0), mk(1), &a0, &a1);
        CHECK(SameView(r), "6 players, 5000 frames, jittered ends: same view on both copies");
        CHECK(a0.GetStats().timeouts == 0 && a1.GetStats().timeouts == 0, "no timeouts (%llu, %llu)",
              (unsigned long long)a0.GetStats().timeouts, (unsigned long long)a1.GetStats().timeouts);
        CHECK(a0.GetStats().ends_seen > 300, "ends seen (%llu)", (unsigned long long)a0.GetStats().ends_seen);
        std::printf("  jittered: %llu ends, longest wait %lld frames\n",
                    (unsigned long long)a0.GetStats().ends_seen, (long long)a0.GetStats().max_wait);
    }

    { // rewind: an end released at frame R is hidden again when frames before R run again
        Voice::Agree a;
        const uint64_t id = 5;
        a.OnFrame(0, 0, 0, 0);
        a.OnStatus(id, 2);
        a.OnFrame(1, 0, 0, 0);
        CHECK(a.OnStatus(id, 3) == 2, "end not visible before agreement");
        const uint8_t s = a.LocalAux();
        a.OnFrame(2, s, s, 0);
        CHECK(a.OnStatus(id, 3) == 3, "visible once both inputs carry it");
        a.OnFrame(1, 0, 0, 0); // rewind to frame 1 (re-run)
        CHECK(a.OnStatus(id, 3) == 2, "hidden again on the re-run of frame 1");
        a.OnFrame(2, s, s, 0);
        CHECK(a.OnStatus(id, 3) == 3, "visible again at frame 2");
    }

    { // an end only copy 0 ever sees (the line was stopped on copy 1 before it ended there): timeout
        const uint64_t id = 9;
        Voice::Agree a0, a1;
        const auto r = Run(
            400, 2, {id}, [](uint64_t, int64_t f) { return f < 10 ? 0u : f < 100 ? 2u : 3u; },
            [](uint64_t, int64_t f) { return f < 10 ? 0u : 2u; }, &a0, &a1);
        CHECK(a0.GetStats().timeouts == 1 && a1.GetStats().timeouts == 1, "both copies time out once (%llu, %llu)",
              (unsigned long long)a0.GetStats().timeouts, (unsigned long long)a1.GetStats().timeouts);
        const int64_t at = FirstFrame(r, 0, id, 3);
        CHECK(at > 100 + Voice::Agree::kTimeoutFrames, "released by the timeout (frame %lld)", (long long)at);
    }

    { // a short gap between two lines that only copy 0's polls catch: taken back, no timeout, later ends agree
        const uint64_t g = 31, v = 32;
        Voice::Agree a0, a1;
        auto r0 = [=](uint64_t id, int64_t f) {
            if (id == g) return f < 10 ? 0u : (f == 60 ? 3u : 2u); // gap seen on frame 60 only
            return Line(f, 5, 100);
        };
        auto r1 = [=](uint64_t id, int64_t f) {
            if (id == g) return f < 10 ? 0u : 2u;
            return Line(f, 5, 101);
        };
        const auto r = Run(300, 2, {g, v}, r0, r1, &a0, &a1);
        CHECK(SameView(r), "gap seen by one copy only: same view on both copies");
        CHECK(a0.GetStats().timeouts == 0, "no timeout (%llu)", (unsigned long long)a0.GetStats().timeouts);
        CHECK(a0.GetStats().cancelled == 1, "the gap end was taken back (%llu)",
              (unsigned long long)a0.GetStats().cancelled);
        const int64_t at = FirstFrame(r, 0, v, 3);
        CHECK(at >= 103 && at <= 106, "the next line's end agreed on time (frame %lld)", (long long)at);
    }

    { // resim: the game plays the next line when it sees the previous one end. Copy 1 rewinds often
      // (depth 1..9, like a join PC predicting the other player's input); its re-runs must see what
      // copy 0 (no rewinds) sees, frame by frame, also when a rewind goes back over a frame where the
      // game started a new line (the 17248 desync, session 4de16971d1973b98).
        struct Game {
            std::map<uint64_t, int64_t> start; // frame the current line started (CRI status in guest memory)
            int plays = 0;
        };
        const std::vector<uint64_t> ids = {101, 202, 303};
        auto len = [](uint64_t id, int c, int n) { return int64_t(20 + id % 7 + (c + n + int(id)) % 3); };
        auto real = [&](const Game& g, uint64_t id, int64_t f, int c) -> uint32_t {
            const auto it = g.start.find(id);
            if (it == g.start.end()) return 0;
            return f - it->second < len(id, c, g.plays) ? 2u : 3u;
        };
        for (int pass = 0; pass < 2; ++pass) {
            const bool rewinds = pass == 1;
            Voice::Agree a[2];
            Game g[2];
            std::vector<uint8_t> pub[2];
            std::vector<std::map<uint64_t, uint32_t>> seen[2];
            std::map<int64_t, Game> kept; // copy 1's saved game state per frame
            const int lag = 16, frames = 3000;
            uint64_t rng = 12345;
            int rewound = 0;
            // One frame of one copy: agreement, then the game reads each player and plays on an end.
            auto step = [&](int c, int64_t f) {
                if (int64_t(pub[c].size()) == f) pub[c].push_back(a[c].LocalAux());
                const uint8_t aux0 = f >= lag ? pub[0][size_t(f - lag)] : 0;
                const uint8_t aux1 = f >= lag ? pub[1][size_t(f - lag)] : 0;
                a[c].OnFrame(f, aux0, aux1, c);
                std::map<uint64_t, uint32_t> m;
                for (const uint64_t id : ids) {
                    const uint32_t s = a[c].OnStatus(id, real(g[c], id, f, c));
                    m[id] = s;
                    if (f == 5 || s == 3) { // first line at frame 5, the next one when the game sees an end
                        g[c].start[id] = f;
                        ++g[c].plays;
                        a[c].OnStatus(id, 2); // the game's own status read right after Play
                    }
                }
                if (int64_t(seen[c].size()) == f) seen[c].push_back(m); else seen[c][size_t(f)] = m;
            };
            for (int64_t f = 0; f < frames; ++f) {
                step(0, f);
                kept[f] = g[1];
                step(1, f);
                rng = rng * 6364136223846793005ull + 1442695040888963407ull;
                if (rewinds && f > 20 && (rng >> 33) % 3 == 0) {
                    const int64_t depth = 1 + int64_t((rng >> 40) % 9);
                    const int64_t to = f - depth + 1;
                    g[1] = kept[to];
                    for (int64_t r = to; r <= f; ++r) {
                        kept[r] = g[1];
                        step(1, r);
                    }
                    ++rewound;
                }
            }
            int first_diff = -1;
            for (int64_t f = 0; f < frames && first_diff < 0; ++f) {
                if (seen[0][size_t(f)] != seen[1][size_t(f)]) first_diff = int(f);
            }
            CHECK(first_diff < 0, "%s: copy 1's game sees what copy 0's sees every frame (first difference at %d)",
                  rewinds ? "with rewinds" : "no rewinds", first_diff);
            CHECK(g[0].plays == g[1].plays && g[0].plays > 100, "%s: same lines played (%d, %d)",
                  rewinds ? "with rewinds" : "no rewinds", g[0].plays, g[1].plays);
            CHECK(a[1].GetStats().timeouts == 0, "%s: no timeouts (%llu)", rewinds ? "with rewinds" : "no rewinds",
                  (unsigned long long)a[1].GetStats().timeouts);
            if (rewinds) {
                std::printf("  resim: %d rewinds, %d lines, %llu unrestored\n", rewound, g[1].plays,
                            (unsigned long long)a[1].GetStats().rewinds_unrestored);
            }
        }
    }

    return Check::Finish("voice_agree_test");
}
