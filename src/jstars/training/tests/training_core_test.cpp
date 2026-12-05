// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// training_core_test.cpp -- host test of src/jstars/training/training_core.h (no game, no emulator).
// Build and run: clang-cl /std:c++20 /EHsc /I <fork>\src training_core_test.cpp, then training_core_test.exe.

#include <cstdio>
#include <cstring>

#include "jstars/training/training_core.h"

using namespace JStars::Training;

static int checks = 0, fails = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            ++fails;                                                                                                   \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                                   \
        }                                                                                                              \
    } while (0)

static Fighter Make(float x, int32_t hp = 400000, int32_t action = 0) {
    Fighter f;
    f.ok = true;
    f.hp = f.red = hp;
    f.hp_max = 400000;
    f.stamina = f.stamina_max = 100000;
    f.action = action;
    f.pos[0] = x;
    f.yaw = x < 0 ? 1.0f : -1.0f;
    return f;
}

// Applies the writes the way the glue does.
static void Apply(Fighter f[2], const Writes& w) {
    for (int i = 0; i < 2; ++i) {
        if (w.hp[i]) {
            f[i].hp = w.hp_val[i];
            f[i].red = w.red_val[i];
        }
        if (w.stamina[i]) {
            f[i].stamina = w.stamina_val[i];
        }
        if (w.place) {
            std::memcpy(f[i].pos, w.pos[i], sizeof f[i].pos);
            f[i].yaw = w.yaw[i];
        }
    }
}

static Writes Run(Core& c, Fighter f[2], PadSample p = {}) {
    const Writes w = c.Step(f, p);
    Apply(f, w);
    return w;
}

static void TestComboAndRefill() {
    Core c;
    Fighter f[2] = {Make(-19.5f), Make(19.5f)};
    Run(c, f);
    // three hits: 7000, 5000, 5000 (x100 units), the dummy in hitstun
    const int32_t hits[3] = {7000, 5000, 5000};
    f[0].action = 23;
    for (int h = 0; h < 3; ++h) {
        f[1].hp -= hits[h]; // status units (HP x100)
        f[1].action = 47;
        Run(c, f);
        for (int k = 0; k < 10; ++k) {
            Run(c, f);
        }
    }
    CHECK(c.readout().combo_live);
    CHECK(c.readout().combo_hits == 3);
    CHECK(c.readout().combo_damage == (7000 + 5000 + 5000) / 100);
    CHECK(c.readout().last_damage == 5000 / 100);
    const int32_t hp_after = f[1].hp;
    CHECK(hp_after == 400000 - 17000);
    // dummy back to stand: combo ends, refill 30 frames later, not before
    f[1].action = 0;
    f[0].action = 0;
    Run(c, f);
    CHECK(!c.readout().combo_live);
    CHECK(c.readout().best_hits == 3);
    for (int k = 0; k < 28; ++k) {
        Run(c, f);
    }
    CHECK(f[1].hp == hp_after);
    Run(c, f);
    Run(c, f);
    CHECK(f[1].hp == 400000);
    CHECK(f[1].red == 400000);
    CHECK(c.readout().hp[1] == 4000);
}

static void TestKoFloor() {
    Core c;
    Fighter f[2] = {Make(-1), Make(1)};
    Run(c, f);
    f[1].hp = 1000; // a big hit
    f[1].action = 62;
    Run(c, f);
    CHECK(f[1].hp == 120000); // 30 % of 400000
    CHECK(c.readout().last_damage == (400000 - 1000) / 100);
    // the next hit counts from the floor, not from the game's value before our write
    f[1].hp -= 5000;
    Run(c, f);
    CHECK(c.readout().combo_hits == 2);
    CHECK(c.readout().last_damage == 50);
    f[1].hp = 0; // KO-level hit
    Run(c, f);
    CHECK(f[1].hp == 120000);
}

static void TestStamina() {
    Core c;
    Fighter f[2] = {Make(-1), Make(1)};
    f[0].stamina = 50000;
    f[1].stamina_max = 200000;
    f[1].stamina = 100000;
    Run(c, f);
    CHECK(f[0].stamina == 100000);
    CHECK(f[1].stamina == 200000);
    Config off;
    off.infinite_stamina = false;
    Core d(off);
    f[0].stamina = 50000;
    const Writes w = d.Step(f, {});
    CHECK(!w.stamina[0]);
}

static void TestAdvantage() {
    Core c;
    Fighter f[2] = {Make(-1), Make(1)};
    Run(c, f);
    // player rush hit on frame t, both still show the old action on the hit frame for the dummy
    f[0].action = 23;
    f[1].hp -= 5000;
    Run(c, f); // hit frame: dummy still "0"
    f[1].action = 47;
    for (int k = 0; k < 9; ++k) {
        Run(c, f); // attacker recovers after 10 frames total
    }
    f[0].action = 0;
    for (int k = 0; k < 4; ++k) {
        Run(c, f); // dummy still in hitstun 4 more frames
    }
    f[1].action = 0;
    Run(c, f);
    CHECK(c.readout().adv_ok);
    CHECK(c.readout().adv == 4);
    // the dummy hits the player and recovers first: negative for the player
    Core d;
    Fighter g[2] = {Make(-1), Make(1)};
    Run(d, g);
    g[1].action = 30;
    g[0].hp -= 5000;
    g[0].action = 47;
    Run(d, g);
    Run(d, g);
    g[1].action = 0;
    for (int k = 0; k < 6; ++k) {
        Run(d, g);
    }
    g[0].action = 0;
    Run(d, g);
    CHECK(d.readout().adv_ok);
    CHECK(d.readout().adv == -6);
}

static void TestChordsAndPlacement() {
    Core c;
    Fighter f[2] = {Make(-19.5f), Make(19.5f)};
    Run(c, f);
    CHECK(c.start_spot().ok);
    f[0].pos[0] = 3;
    f[1].pos[0] = 4;
    // L3+R3 + Up: save
    PadSample p;
    p.buttons = Btn::L3 | Btn::R3 | Btn::Up;
    Writes w = Run(c, f, p);
    CHECK(!w.place);
    CHECK(c.saved_spot().ok && c.saved_spot().pos[0][0] == 3);
    // held: no repeat
    w = Run(c, f, p);
    CHECK(!w.place);
    // release, move, chord alone: start spots
    Run(c, f);
    f[0].pos[0] = 10;
    f[1].hp = 300000;
    p.buttons = Btn::L3 | Btn::R3;
    w = Run(c, f, p);
    CHECK(w.place);
    CHECK(f[0].pos[0] == -19.5f && f[1].pos[0] == 19.5f);
    CHECK(f[0].yaw == 1.0f && f[1].yaw == -1.0f);
    Run(c, f);
    CHECK(f[1].hp == 400000); // settle refills at once
    // Down: saved spot
    p.buttons = Btn::L3 | Btn::R3 | Btn::Down;
    w = Run(c, f, p);
    CHECK(w.place && f[0].pos[0] == 3 && f[1].pos[0] == 4);
    // the game never sees the chord or the d-pad while the chord is held
    const PadSample g = c.PlayerPad(p);
    CHECK((g.buttons & (Btn::L3 | Btn::R3 | Btn::Down)) == 0);
    PadSample q;
    q.buttons = Btn::L3 | Btn::Square;
    CHECK(c.PlayerPad(q).buttons == q.buttons);
}

static void TestRecordPlayback() {
    Core c;
    Fighter f[2] = {Make(-1), Make(1)};
    Run(c, f);
    PadSample chord_l;
    chord_l.buttons = Btn::L3 | Btn::R3 | Btn::Left;
    Run(c, f, chord_l);
    CHECK(c.dummy_mode() == DummyMode::Recording);
    Run(c, f); // release (recorded: neutral)
    // while recording the player's pad is neutral and goes to the dummy
    PadSample s1;
    s1.buttons = Btn::Square;
    s1.lx = 255;
    CHECK(c.PlayerPad(s1).buttons == 0 && c.PlayerPad(s1).lx == 128);
    PadSample out;
    CHECK(c.DummyPad(s1, &out) && out.buttons == Btn::Square && out.lx == 255);
    Run(c, f, s1);
    PadSample s2;
    s2.buttons = Btn::Cross;
    Run(c, f, s2);
    Run(c, f, chord_l); // stop (chord frames are not stored)
    CHECK(c.dummy_mode() == DummyMode::Idle);
    const size_t n = c.readout().recorded;
    CHECK(n == 3); // release, s1, s2
    CHECK(!c.DummyPad(s1, &out));
    // play
    Run(c, f);
    PadSample chord_r;
    chord_r.buttons = Btn::L3 | Btn::R3 | Btn::Right;
    Run(c, f, chord_r);
    CHECK(c.dummy_mode() == DummyMode::Playing);
    std::vector<uint32_t> seen;
    for (size_t k = 0; k < n * 2; ++k) {
        CHECK(c.DummyPad({}, &out));
        seen.push_back(out.buttons);
        Run(c, f);
    }
    // the loop starts at frame 0 of the recording and repeats
    CHECK(seen[0] == 0);
    CHECK(seen[1] == Btn::Square);
    CHECK(seen[2] == Btn::Cross);
    CHECK(seen[1 + n] == Btn::Square);
    Run(c, f);
    Run(c, f, chord_r);
    CHECK(c.dummy_mode() == DummyMode::Idle);
}

static void TestHistoryAndText() {
    Core c;
    Fighter f[2] = {Make(-1), Make(1)};
    PadSample p;
    p.lx = 255; // forward (6)
    Run(c, f, p);
    Run(c, f, p);
    p.buttons = Btn::Square;
    Run(c, f, p);
    CHECK(c.history().size() == 2);
    CHECK(c.history()[0].dir == 6 && c.history()[0].buttons == Btn::Square);
    CHECK(c.history()[1].frames == 2);
    CHECK(HistoryText(c.history()[0]) == "6 SQ  1");
    CHECK(StickDir(128, 128) == 5 && StickDir(0, 0) == 7 && StickDir(255, 255) == 3 && StickDir(128, 0) == 8);
    const auto lines = ReadoutLines(c.readout(), c.history(), 3);
    CHECK(lines.size() == 6);
    CHECK(lines[1].find("Advantage -") != std::string::npos);
}

static void TestNotOk() {
    Core c;
    Fighter f[2] = {Make(-1), Fighter{}};
    const Writes w = c.Step(f, {});
    CHECK(!w.hp[0] && !w.stamina[0] && !w.place);
    CHECK(!c.start_spot().ok);
    c.NewFight();
    CHECK(c.frames() == 0);
}

int main() {
    TestComboAndRefill();
    TestKoFloor();
    TestStamina();
    TestAdvantage();
    TestChordsAndPlacement();
    TestRecordPlayback();
    TestHistoryAndText();
    TestNotOk();
    std::printf("training_core_test: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
