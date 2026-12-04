// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// latency_probe_test.cpp -- host test of the input-latency detector (jstars/latency_probe_core.*). Synthetic frames at
// 30 fps: an idle fighter, a press, a reaction N frames later, flips and presents. No game, no GPU.
//
// Asserted: the reaction frame and latency in frames/ms for state, jump and move reactions; the present is the first
// flip submitted after the reaction boundary (lower bound the one before); seen_frame follows the input delay
// (netplay); re-run boundaries are skipped and counted; idle animation loops do not trigger by default; an unquiet
// fighter (walking, or reacting already) is flagged; a press with no reaction times out with -1; a control swap
// (the other fighter reacts) shows in first_fighters / owner_first; "seen" watches from game input edges with
// de-duplication; the auto owner (first quiet fighter, then learned); the CSV line has as many fields as the header; signal parsing.
// Netplay 2P (two pad reads, two boundaries per game frame): frames count game frames, ms unchanged; the 2P auto
// owner is the fighter that reacts first to that player's presses and not to the other player's (a busy owner, a
// partner and an effect slot that react to everybody do not win).
//   build: cl /std:c++20 /EHsc /I src src\jstars\latency_probe_core.cpp src\jstars\tests\latency_probe_test.cpp

#include <cstdio>
#include <string>
#include <vector>

#include "jstars/latency_probe_core.h"

using namespace JStars::LatencyProbe;

static int fails = 0, checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++fails;                                                                                                   \
        }                                                                                                              \
    } while (0)

constexpr double kFrame = 1000.0 / 30.0;

// A small game: fighters 0 and 1 idle, flips submitted after each boundary and presented `present_lag` ms later.
struct Sim {
    Detector det;
    double t = 0;
    uint64_t submits = 0, presents = 0;
    std::vector<std::pair<uint64_t, double>> pending; // seq -> present time
    std::array<FighterSample, kMaxFighters> f{};
    double present_lag = 20.0;
    NetInfo net;

    bool grouped = false;

    explicit Sim(const Config& c) : det(c), grouped(c.group_pad_reads) {
        for (int i = 0; i < 2; ++i) {
            f[size_t(i)].valid = true;
            f[size_t(i)].state = 120;
            f[size_t(i)].x = i == 0 ? -19.5f : 19.5f;
            f[size_t(i)].z = 8.4f;
        }
    }
    void Presents(double until) {
        for (size_t i = 0; i < pending.size();) {
            if (pending[i].second <= until) {
                det.OnPresent(pending[i].first, pending[i].second, 1e6 + pending[i].second);
                pending.erase(pending.begin() + std::ptrdiff_t(i));
            } else {
                ++i;
            }
        }
    }
    // One game frame: boundary sample (state of the previous frame), then idle animation time, then the flip.
    void Boundary(bool rerun = false, int pad = -1, bool step = true) {
        Presents(t);
        Sample s;
        s.t_ms = t;
        s.rerun = rerun;
        s.read_pad = pad;
        s.fighters = f;
        s.net = net;
        det.OnSample(s);
        if (!rerun && step) {
            for (auto& x : f) {
                x.x += x.vx;
                x.z += x.vz;
                x.anim_t += 1.0f / 30.0f;
                if (x.anim_t > 2.0f) {
                    x.anim_t = 0; // idle loop restarts its animation every 2 s
                }
            }
        }
    }
    void Flip() {
        ++submits;
        det.OnFlipSubmitted(submits);
        pending.push_back({submits, t + 5.0 + present_lag});
    }
    void Advance() { t += kFrame; }
    // n plain frames
    void Run(int n) {
        for (int i = 0; i < n; ++i) {
            Boundary();
            Flip();
            Advance();
        }
    }
    std::vector<Row> Done() {
        Presents(t + 1000);
        return det.TakeRows();
    }
};

static Config Cfg() {
    Config c;
    c.probe_buttons = 0x4000; // CROSS
    c.fighter_of_player = {0, 1, -1, -1};
    return c;
}

// Press read by frame P; the game reacts on its state `react_after` frames later via `apply`.
template <class F>
static Row PressAndReact(Sim& sim, int react_after, F apply, int player = 0, int delay = 0) {
    sim.Run(30);
    sim.Boundary();                                 // boundary of the press frame P
    sim.det.OnPress(player, 0x4000, sim.t, 1e6 + sim.t);
    if (delay == 0) {
        sim.det.OnGameInput(player, 0x4000, false, sim.t, 1e6 + sim.t);
    }
    sim.Flip();
    sim.Advance();
    for (int i = 1; i <= 60; ++i) {
        if (i == react_after) {
            apply(sim); // the simulation of frame P + react_after - 1 changed the fighter: seen at boundary P + i
        }
        sim.Boundary();
        if (i == delay) {
            sim.det.OnGameInput(player, 0x4000, false, sim.t, 1e6 + sim.t);
        }
        sim.Flip();
        sim.Advance();
    }
    const auto rows = sim.Done();
    CHECK(rows.size() == 1);
    return rows.empty() ? Row{} : rows[0];
}

static void TestJump() {
    Sim sim(Cfg());
    const Row r = PressAndReact(sim, 3, [](Sim& s) {
        s.f[0].y = 0.4f;
        s.f[0].vy = 0.3f;
    });
    CHECK(r.kind == "script");
    CHECK(r.player == 0 && r.fighter == 0);
    CHECK(r.press_frame == 30);
    CHECK(r.seen_frame == 30);
    CHECK(r.reaction_frame == 33);
    CHECK(r.latency_frames == 3);
    CHECK(r.signals == kJump);
    CHECK(r.jump_frame == 33 && r.state_frame == -1);
    CHECK(r.quiet);
    CHECK(r.owner_first && r.first_fighters == "0");
    // Press at t(30); reaction boundary at t(33); its flip is submitted right after: present = t(33) + 25.
    const double press = 30 * kFrame, react = 33 * kFrame;
    CHECK(std::abs(r.press_ms - press) < 1e-6);
    CHECK(std::abs(r.reaction_ms - react) < 1e-6);
    CHECK(std::abs(r.present_ms - (react + 25.0)) < 1e-6);
    CHECK(std::abs(r.present_lo_ms - (react - kFrame + 25.0)) < 1e-6);
    CHECK(std::abs(r.latency_ms - (3 * kFrame + 25.0)) < 1e-6);
    CHECK(std::abs(r.frame_ms - kFrame) < 1e-6);
    CHECK(std::abs(r.present_abs_ms - (1e6 + react + 25.0)) < 1e-6);
}

static void TestStateAndMove() {
    Sim sim(Cfg());
    const Row r = PressAndReact(sim, 2, [](Sim& s) {
        s.f[0].state = 31;
        s.f[0].anim_t = 0;
    });
    CHECK(r.reaction_frame == 32 && r.signals == kState && r.latency_frames == 2);
    CHECK(r.anim_frame == 32); // recorded, not a trigger by default
    Sim sim2(Cfg());
    const Row m = PressAndReact(sim2, 4, [](Sim& s) {
        s.f[0].x += 0.3f;
        s.f[0].vx = 0.3f;
    });
    CHECK(m.reaction_frame == 34 && m.signals == kMove);
}

static void TestNetplayDelay() {
    Sim sim(Cfg());
    sim.net.netplay = true;
    sim.net.delay = 2;
    sim.net.rtt_ms = 12.5;
    const Row r = PressAndReact(
        sim, 3, [](Sim& s) { s.f[1].state = 31; }, /*player*/ 1, /*delay*/ 2);
    CHECK(r.player == 1 && r.fighter == 1);
    CHECK(r.seen_frame == 32);
    CHECK(r.reaction_frame == 33);
    CHECK(r.net.netplay && r.net.delay == 2 && r.net.rtt_ms == 12.5);
}

static void TestRerunSkipped() {
    Sim sim(Cfg());
    sim.Run(30);
    sim.Boundary();
    sim.det.OnPress(0, 0x4000, sim.t, 0);
    sim.Flip();
    sim.Advance();
    sim.Run(2);
    // A rewind: three re-run boundaries; the change appears during the re-run, must count from the next presented one.
    sim.f[0].state = 50;
    for (int i = 0; i < 3; ++i) {
        sim.Boundary(true);
    }
    sim.Run(30);
    const auto rows = sim.Done();
    CHECK(rows.size() == 1);
    if (!rows.empty()) {
        CHECK(rows[0].reaction_frame == 33);
        CHECK(rows[0].rerun_samples == 3);
    }
}

static void TestIdleLoopNoTrigger() {
    Sim sim(Cfg());
    sim.Run(50); // anim time at ~1.66 s, wraps at 2 s during the watch
    sim.Boundary();
    sim.det.OnPress(0, 0x4000, sim.t, 0);
    sim.Flip();
    sim.Advance();
    sim.Run(60);
    const auto rows = sim.Done();
    CHECK(rows.size() == 1);
    if (!rows.empty()) {
        CHECK(rows[0].reaction_frame == -1);
        CHECK(rows[0].latency_ms == -1);
        CHECK(rows[0].anim_frame > 0); // the loop restart is seen but does not trigger
        CHECK(rows[0].first_fighters == "-");
    }
    // With anim as a trigger it does.
    Config c = Cfg();
    c.triggers |= kAnim;
    Sim s2(c);
    s2.Run(50);
    s2.Boundary();
    s2.det.OnPress(0, 0x4000, s2.t, 0);
    s2.Flip();
    s2.Advance();
    s2.Run(60);
    const auto r2 = s2.Done();
    CHECK(r2.size() == 1 && r2[0].reaction_frame > 0 && r2[0].signals == kAnim);
}

static void TestUnquiet() {
    Sim sim(Cfg());
    sim.Run(30);
    sim.f[0].vx = 0.2f; // walking at the press
    sim.Run(3);
    sim.Boundary();
    sim.det.OnPress(0, 0x4000, sim.t, 0);
    sim.Flip();
    sim.Advance();
    sim.f[0].state = 77;
    sim.Run(30);
    auto rows = sim.Done();
    CHECK(rows.size() == 1 && !rows[0].quiet && rows[0].reaction_frame >= 0);

    Sim s2(Cfg());
    s2.Run(30);
    s2.f[0].state = 5; // a state change 3 frames before the press
    s2.Run(3);
    s2.Boundary();
    s2.det.OnPress(0, 0x4000, s2.t, 0);
    s2.Flip();
    s2.Advance();
    s2.Run(50);
    rows = s2.Done();
    CHECK(rows.size() == 1 && !rows[0].quiet);
}

static void TestSwap() {
    Sim sim(Cfg());
    const Row r = PressAndReact(sim, 2, [](Sim& s) { s.f[1].state = 31; }); // P1 pressed, fighter 1 moved
    CHECK(r.reaction_frame == -1);
    CHECK(r.first_fighters == "1");
    CHECK(!r.owner_first);
}

static void TestSeenWatches() {
    Sim sim(Cfg());
    sim.Run(30);
    // The other PC's press arrives as a rising edge on player 1's reads.
    sim.Boundary();
    sim.det.OnGameInput(1, 0x4000, false, sim.t, 0);
    sim.det.OnGameInput(1, 0x4000, false, sim.t, 0); // held: no new edge
    sim.Flip();
    sim.Advance();
    sim.Boundary();
    sim.det.OnGameInput(1, 0, false, sim.t, 0);
    sim.f[1].y = 0.2f;
    sim.Flip();
    sim.Advance();
    // A rewind replays the same press 1 frame later: de-duplicated.
    sim.det.OnGameInput(1, 0x4000, true, sim.t, 0);
    sim.det.OnGameInput(1, 0, true, sim.t, 0);
    // Buttons outside probe_buttons do not start watches.
    sim.det.OnGameInput(0, 0x0008, false, sim.t, 0);
    sim.Run(60);
    const auto rows = sim.Done();
    CHECK(rows.size() == 1);
    if (!rows.empty()) {
        CHECK(rows[0].kind == "seen" && rows[0].player == 1 && rows[0].fighter == 1);
        CHECK(rows[0].press_frame == 30 && rows[0].seen_frame == 30);
        CHECK(rows[0].reaction_frame == 32 && rows[0].signals == kJump);
        CHECK(rows[0].latency_ms > 0);
    }
}

static void TestCsvAndParse() {
    Row r;
    r.kind = "script";
    const std::string h = Detector::CsvHeader(), l = Detector::CsvLine(r);
    size_t hc = 0, lc = 0;
    for (char c : h) hc += c == ',';
    for (char c : l) lc += c == ',';
    CHECK(hc == lc);
    CHECK(ParseSignals("state,jump") == (kState | kJump));
    CHECK(ParseSignals("Move|ANIM") == (kMove | kAnim));
    CHECK(ParseSignals("bogus") == 0);
    CHECK(SignalNames(kState | kMove) == "state|move");
    CHECK(SignalNames(0) == "-");
}

static void TestFlushAndWatching() {
    Sim sim(Cfg());
    sim.Run(30);
    CHECK(!sim.det.Watching());
    sim.Boundary();
    sim.det.OnPress(0, 0x4000, sim.t, 0);
    CHECK(sim.det.Watching());
    sim.det.Flush();
    const auto rows = sim.det.TakeRows();
    CHECK(rows.size() == 1 && rows[0].reaction_frame == -1);
    CHECK(!sim.det.Watching());
}

// Auto owner: the first quiet fighter to react; a walking COM fighter is not a candidate; after three agreeing
// presses the owner is learned and only it counts.
static void TestAutoOwner() {
    Config c = Cfg();
    c.fighter_of_player = {-1, -1, -1, -1};
    Sim sim(c);
    sim.f[2].valid = true; // a COM partner, walking the whole time
    sim.f[2].vx = 0.2f;
    std::vector<Row> rows;
    for (int k = 0; k < 5; ++k) {
        sim.Run(20);
        sim.Boundary();
        sim.det.OnPress(0, 0x4000, sim.t, 0);
        sim.Flip();
        sim.Advance();
        sim.Run(1);
        if (k == 4) {
            sim.f[1].state = 99; // the other player's fighter reacts first this time
        }
        sim.Run(1);
        sim.f[0].y = 0.5f; // reaction of fighter 0 at press + 3
        sim.f[0].vy = 0.2f;
        sim.Run(8);
        sim.f[0].y = 0;
        sim.f[0].vy = 0;
        sim.f[1].state = 120;
        sim.Run(20);
        for (const auto& r : sim.det.TakeRows()) {
            rows.push_back(r);
        }
    }
    for (const auto& r : sim.Done()) {
        rows.push_back(r);
    }
    CHECK(rows.size() == 5);
    if (rows.size() == 5) {
        for (int k = 0; k < 3; ++k) {
            CHECK(rows[k].owner_source == "first" && rows[k].fighter == 0 && rows[k].latency_frames == 3);
            CHECK(rows[k].quiet);
        }
        CHECK(rows[3].owner_source == "learned" && rows[3].fighter == 0 && rows[3].latency_frames == 3);
        CHECK(rows[4].owner_source == "learned" && rows[4].fighter == 0 && rows[4].latency_frames == 3);
        CHECK(rows[4].first_fighters == "1" && !rows[4].owner_first);
        CHECK(rows[4].fired.find("1:") != std::string::npos);
        CHECK(rows[0].fired.find("2:") == std::string::npos); // walking from the start: never a fresh signal
    }
}

// One netplay 2P game frame: the game reads pad 1 then pad 2, every read a boundary (no simulation in between).
// `press` = 0 / 1: that player's pad read returns CROSS this frame (a "seen" edge); -1: nobody presses.
static void Frame2(Sim& sim, int press = -1) {
    // The glue skips reading fighters exactly when the detector ignores them: pad 2's read when grouping.
    sim.Boundary(false, 0, false);
    CHECK(!sim.det.ContinuesFrame(0));
    CHECK(sim.det.ContinuesFrame(1) == sim.grouped);
    sim.det.OnGameInput(0, press == 0 ? 0x4000 : 0, false, sim.t, 1e6 + sim.t);
    sim.Boundary(false, 1, true);
    sim.det.OnGameInput(1, press == 1 ? 0x4000 : 0, false, sim.t + 0.1, 1e6 + sim.t + 0.1);
    sim.Flip();
    sim.Advance();
}

// Two reads per game frame: with grouping the press and reaction are counted in game frames (3, ~33 ms per frame)
// and reads_per_frame is 2; without it (the old behaviour) the same reaction counts 6 pad reads at ~17 ms. The ms
// latency is the same either way.
static void TestTwoReadsPerFrame() {
    for (const bool group : {true, false}) {
        Config c = Cfg();
        c.group_pad_reads = group;
        Sim sim(c);
        for (int i = 0; i < 30; ++i) {
            Frame2(sim);
        }
        // Game frame 30: P2's read returns the press; the game reacts on its state 3 game frames later.
        Frame2(sim, 1);
        for (int i = 1; i <= 40; ++i) {
            if (i == 3) {
                sim.f[1].state = 31;
            }
            Frame2(sim);
        }
        const auto rows = sim.Done();
        CHECK(rows.size() == 1);
        if (rows.empty()) {
            continue;
        }
        const Row& r = rows[0];
        CHECK(r.kind == "seen" && r.player == 1 && r.fighter == 1);
        // Press at t(30) + 0.1 (pad 2 read); reaction boundary at t(33) (pad 1 read); present = t(33) + 25.
        CHECK(std::abs(r.latency_ms - (3 * kFrame + 25.0 - 0.1)) < 1e-6);
        if (group) {
            CHECK(r.press_frame == 30 && r.seen_frame == 30);
            CHECK(r.reaction_frame == 33 && r.latency_frames == 3);
            CHECK(std::abs(r.frame_ms - (3 * kFrame - 0.1) / 3) < 1e-6);
            CHECK(r.reads_per_frame == 2);
            CHECK(sim.det.ReadsPerFrame() == 2);
        } else {
            CHECK(r.press_frame == 61 && r.reaction_frame == 66 && r.latency_frames == 5);
            CHECK(r.reads_per_frame == 1);
        }
    }
    // Offline (one boundary per frame, pad index known): grouping on changes nothing.
    Config c = Cfg();
    c.group_pad_reads = true;
    Sim sim(c);
    sim.Run(30);
    sim.Boundary(false, 0);
    sim.det.OnPress(0, 0x4000, sim.t, 1e6 + sim.t);
    sim.Flip();
    sim.Advance();
    sim.Run(2);
    sim.f[0].state = 31;
    sim.Run(30);
    const auto rows = sim.Done();
    CHECK(rows.size() == 1 && rows[0].latency_frames == 3 && rows[0].reads_per_frame == 1);
}

// 2P netplay auto owner. Fighters: 0 = P1 (busy: its state changes just before every P1 press, so never "quiet"),
// 4 = P2, 1 = a COM partner that reacts to every press one frame after the owner, 5 = an effect slot that reacts to
// every press on the same frame as the owner; P2's fighter also reacts first to some P1 presses (hit). The 1P rule (first quiet fighter to react, then the quiet vote) picks
// 5 for P1; the 2P rule must settle on P1 -> 0, P2 -> 4.
static void TestWrongOwner2P() {
    Config c = Cfg();
    c.fighter_of_player = {-1, -1, -1, -1};
    c.group_pad_reads = true;
    Sim sim(c);
    for (const int i : {1, 4, 5}) {
        sim.f[size_t(i)].valid = true;
        sim.f[size_t(i)].state = 120;
        sim.f[size_t(i)].x = float(i);
    }
    std::vector<Row> rows;
    const auto press = [&](int player, bool p2_hit) {
        const int owner = player == 0 ? 0 : 4;
        if (player == 0) {
            for (int i = 0; i < 20; ++i) {
                Frame2(sim);
            }
            sim.f[0].state = 7; // P1's fighter is busy (hit stun ends) 3 frames before the press
            for (int i = 0; i < 3; ++i) {
                Frame2(sim);
            }
            sim.f[0].state = 120;
        } else {
            for (int i = 0; i < 23; ++i) {
                Frame2(sim);
            }
        }
        Frame2(sim, player);
        sim.f[size_t(owner)].state = 31; // owner and effect slot: seen at the next frame
        sim.f[5].state = 50;
        if (p2_hit) {
            sim.f[4].state = 70; // P1's attack hits P2's fighter on the same frame: the owner is not exclusive
        }
        Frame2(sim);
        sim.f[1].state = 60; // partner a frame later
        Frame2(sim);
        for (int i = 0; i < 8; ++i) {
            Frame2(sim);
        }
        for (const int f : {0, 1, 4, 5}) {
            sim.f[size_t(f)].state = 120;
        }
        for (int i = 0; i < 12; ++i) {
            Frame2(sim);
        }
        for (const auto& r : sim.det.TakeRows()) {
            rows.push_back(r);
        }
    };
    for (int k = 0; k < 8; ++k) {
        press(0, k % 3 == 2);
        press(1, false);
    }
    for (const auto& r : sim.Done()) {
        rows.push_back(r);
    }
    CHECK(rows.size() == 16);
    CHECK(sim.det.LearnedOwner(0) == 0);
    CHECK(sim.det.LearnedOwner(1) == 4);
    if (rows.size() == 16) {
        CHECK(rows[0].owner_source == "first" && rows[0].fighter == 5); // the old rule's wrong pick
        for (size_t i = 12; i < 16; ++i) {
            const Row& r = rows[i];
            CHECK(r.owner_source == "learned");
            CHECK(r.fighter == (r.player == 0 ? 0 : 4));
            CHECK(r.latency_frames == 1 && r.owner_first);
            CHECK(r.reads_per_frame == 2);
        }
    }
}

int main() {
    TestTwoReadsPerFrame();
    TestWrongOwner2P();
    TestAutoOwner();
    TestJump();
    TestStateAndMove();
    TestNetplayDelay();
    TestRerunSkipped();
    TestIdleLoopNoTrigger();
    TestUnquiet();
    TestSwap();
    TestSeenWatches();
    TestCsvAndParse();
    TestFlushAndWatching();
    std::printf("latency_probe_test: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
