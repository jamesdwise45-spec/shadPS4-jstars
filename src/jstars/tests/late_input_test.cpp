// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// late_input_test.cpp -- host test of late input sampling's pure part (input/late_input_core.*). No SDL, no game.
//
// Asserted: the first sample of a pad emits only non-neutral buttons/axes; an unchanged sample emits nothing; a
// press/release emits exactly one edge; the event sequence replayed into a model of the binding state (pressed
// buttons, last axis value per slot) gives the same final state the per-event path would; change order is fixed
// (buttons by index, then axes by index), so two runs of the same samples emit identical lists; slots are
// independent; a pad swap recenters the old pad (held buttons up, axes to 0) before diffing the new one; a pad going
// away recenters it; an empty slot emits nothing; Reset starts from neutral; the gate reuses a sample inside the
// window, samples again at/after it and after a clock step back; window 0 samples every read; env parsing.
//   build: cl /std:c++20 /EHsc /I src src\input\late_input_core.cpp src\jstars\tests\late_input_test.cpp

#include <cstdio>
#include <map>
#include <set>
#include <vector>

#include "input/late_input_core.h"

using namespace Input::LateInput;

static int fails = 0, checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++fails;                                                                                                   \
        }                                                                                                              \
    } while (0)

// What the bindings end up holding after a list of changes (UpdatePressedKeys' view).
struct Model {
    std::set<std::pair<int, int>> pressed;     // (slot, button)
    std::map<std::pair<int, int>, int> axes;   // (slot, axis) -> raw value
    void Apply(const std::vector<Change>& cs) {
        for (const auto& c : cs) {
            if (c.kind == Change::Kind::Button) {
                if (c.down) {
                    pressed.insert({c.slot, c.index});
                } else {
                    pressed.erase({c.slot, c.index});
                }
            } else {
                axes[{c.slot, c.index}] = c.value;
            }
        }
    }
};

static int kPadA = 1, kPadB = 2;

int main() {
    // First sample: only non-neutral inputs.
    {
        Differ d;
        PadSample s;
        s.pad = &kPadA;
        s.buttons[0] = true;
        s.axes[1] = -32768;
        std::vector<Change> out;
        d.Diff(0, s, out);
        CHECK(out.size() == 2);
        CHECK(out[0].kind == Change::Kind::Button && out[0].index == 0 && out[0].down && out[0].slot == 0);
        CHECK(out[1].kind == Change::Kind::Axis && out[1].index == 1 && out[1].value == -32768);
        out.clear();
        d.Diff(0, s, out);
        CHECK(out.empty()); // unchanged
        s.buttons[0] = false;
        d.Diff(0, s, out);
        CHECK(out.size() == 1 && !out[0].down && out[0].index == 0);
    }
    // Fixed order: buttons by index then axes, independent of the order things changed in.
    {
        Differ d1, d2;
        PadSample s;
        s.pad = &kPadA;
        s.buttons[5] = true;
        s.buttons[2] = true;
        s.axes[4] = 100;
        s.axes[0] = 200;
        std::vector<Change> o1, o2;
        d1.Diff(0, s, o1);
        d2.Diff(0, s, o2);
        CHECK(o1.size() == 4);
        CHECK(o1[0].index == 2 && o1[1].index == 5 && o1[2].index == 0 && o1[3].index == 4);
        CHECK(o1.size() == o2.size());
        bool same = true;
        for (size_t i = 0; i < o1.size() && i < o2.size(); ++i) {
            same = same && o1[i].kind == o2[i].kind && o1[i].index == o2[i].index && o1[i].down == o2[i].down &&
                   o1[i].value == o2[i].value && o1[i].slot == o2[i].slot;
        }
        CHECK(same);
    }
    // A run of samples ends in the same binding state as the samples themselves (what per-event delivery gives).
    {
        Differ d;
        Model m;
        PadSample s;
        s.pad = &kPadA;
        unsigned rng = 12345;
        for (int step = 0; step < 2000; ++step) {
            rng = rng * 1103515245u + 12345u;
            const int b = (rng >> 8) % kButtons;
            s.buttons[b] = !s.buttons[b];
            rng = rng * 1103515245u + 12345u;
            const int a = (rng >> 8) % kAxes;
            s.axes[a] = int16_t((rng >> 4) & 0xffff);
            std::vector<Change> out;
            d.Diff(1, s, out);
            m.Apply(out);
            bool match = true;
            for (int i = 0; i < kButtons; ++i) {
                match = match && (m.pressed.count({1, i}) != 0) == s.buttons[i];
            }
            for (int i = 0; i < kAxes; ++i) {
                const auto it = m.axes.find({1, i});
                const int v = it == m.axes.end() ? 0 : it->second;
                match = match && v == s.axes[i];
            }
            if (!match) {
                CHECK(match);
                break;
            }
        }
        ++checks;
    }
    // Slots are independent.
    {
        Differ d;
        PadSample a, b;
        a.pad = &kPadA;
        b.pad = &kPadB;
        a.buttons[3] = true;
        std::vector<Change> out;
        d.Diff(0, a, out);
        d.Diff(1, b, out);
        CHECK(out.size() == 1 && out[0].slot == 0);
        out.clear();
        b.buttons[3] = true;
        d.Diff(1, b, out);
        d.Diff(0, a, out);
        CHECK(out.size() == 1 && out[0].slot == 1);
    }
    // Pad swap in a slot: recenter the old pad first, then diff the new one from neutral.
    {
        Differ d;
        Model m;
        PadSample a;
        a.pad = &kPadA;
        a.buttons[0] = true;
        a.buttons[7] = true;
        a.axes[2] = 5000;
        std::vector<Change> out;
        d.Diff(0, a, out);
        m.Apply(out);
        out.clear();
        PadSample b;
        b.pad = &kPadB;
        b.buttons[7] = true;
        d.Diff(0, b, out);
        // recenter: 0 up, 7 up, axis2 -> 0; then new: 7 down
        CHECK(out.size() == 4);
        CHECK(out[0].kind == Change::Kind::Button && out[0].index == 0 && !out[0].down);
        CHECK(out[1].kind == Change::Kind::Button && out[1].index == 7 && !out[1].down);
        CHECK(out[2].kind == Change::Kind::Axis && out[2].index == 2 && out[2].value == 0);
        CHECK(out[3].kind == Change::Kind::Button && out[3].index == 7 && out[3].down);
        m.Apply(out);
        CHECK(m.pressed.size() == 1 && m.pressed.count({0, 7}) == 1);
        // Pad goes away: recenter only.
        out.clear();
        PadSample none;
        d.Diff(0, none, out);
        CHECK(out.size() == 1 && !out[0].down && out[0].index == 7);
        m.Apply(out);
        CHECK(m.pressed.empty());
        // Empty slot stays quiet.
        out.clear();
        d.Diff(0, none, out);
        CHECK(out.empty());
        // Out-of-range slot ignored.
        d.Diff(kSlots, a, out);
        d.Diff(-1, a, out);
        CHECK(out.empty());
    }
    // Reset: next sample starts from neutral again.
    {
        Differ d;
        PadSample a;
        a.pad = &kPadA;
        a.buttons[1] = true;
        std::vector<Change> out;
        d.Diff(2, a, out);
        d.Reset();
        out.clear();
        d.Diff(2, a, out);
        CHECK(out.size() == 1 && out[0].down);
    }
    // Gate.
    {
        Gate g(2000);
        CHECK(g.ShouldSample(1000));
        CHECK(g.SampleTime() == 1000);
        CHECK(!g.ShouldSample(1000));
        CHECK(!g.ShouldSample(2999));
        CHECK(g.SampleTime() == 1000);
        CHECK(g.ShouldSample(3000));
        CHECK(g.SampleTime() == 3000);
        CHECK(g.ShouldSample(500)); // clock went back: sample
        Gate every(0);
        CHECK(every.ShouldSample(10));
        CHECK(every.ShouldSample(10));
        CHECK(every.ShouldSample(11));
        Gate first(2000);
        CHECK(first.ShouldSample(0)); // the very first read always samples, even at time 0
        CHECK(!first.ShouldSample(1));
    }
    // Env parsing.
    {
        CHECK(!ParseEnabled(nullptr));
        CHECK(!ParseEnabled(""));
        CHECK(!ParseEnabled("0"));
        CHECK(!ParseEnabled("off"));
        CHECK(ParseEnabled("1"));
        CHECK(ParseEnabled("on"));
        CHECK(ParseEnabled("true"));
        CHECK(ParseReuseUs(nullptr) == 2000);
        CHECK(ParseReuseUs("") == 2000);
        CHECK(ParseReuseUs("0") == 0);
        CHECK(ParseReuseUs("500") == 500);
        CHECK(ParseReuseUs("33000") == 33000);
        CHECK(ParseReuseUs("33001") == 2000);
        CHECK(ParseReuseUs("-1") == 2000);
        CHECK(ParseReuseUs("12x") == 2000);
    }
    std::printf("late_input_test: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
