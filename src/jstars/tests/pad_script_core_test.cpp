// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// pad_script_core_test.cpp -- host test of the pad script's FRAMEZERO segments and gates (jstars/pad_script_core.*).
// No game: synthetic frame numbers and file-read counters.
//
// Asserted: time parsing; gate parsing (plain, now, quiet, when, fight, max, errors); Arm fires now/plain at once;
// quiet needs a read after arming and then Q read-free boundaries, and restarts its count on every read; when fires
// on a match with zero = next boundary and ignores unresolved values; max fires a timeout; FramesSince per segment;
// Superseded once a later segment fired; Binder binds frame times to the last FRAMEZERO above (segment 0 before the
// first); a simulated menu walk where a load ends early drops the stale presses of the previous segment.
//   build: cl /std:c++20 /EHsc /I src src\jstars\pad_script_core.cpp src\jstars\tests\pad_script_core_test.cpp

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "jstars/pad_script_core.h"

using namespace JStars::PadScript::Core;

static int fails = 0, checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++fails;                                                                                                   \
        }                                                                                                              \
    } while (0)

static std::vector<std::string> W(std::initializer_list<const char*> w) {
    return std::vector<std::string>(w.begin(), w.end());
}

int main() {
    // ---- times
    Time t;
    CHECK(ParseTime("12.5", &t) && !t.frames && t.value == 12.5);
    CHECK(ParseTime("f120", &t) && t.frames && t.value == 120);
    CHECK(ParseTime("F7", &t) && t.frames && t.value == 7);
    CHECK(!ParseTime("f12x", &t));
    CHECK(!ParseTime("abc", &t));

    // ---- gate parsing
    Gate g;
    std::string err;
    CHECK(ParseGate({}, &g, &err) && g.kind == GateKind::Plain && g.max_wait == -1);
    CHECK(ParseGate(W({"now"}), &g, &err) && g.kind == GateKind::Now);
    CHECK(ParseGate(W({"quiet", "30"}), &g, &err) && g.kind == GateKind::Quiet && g.quiet == 30);
    CHECK(ParseGate(W({"quiet", "30", "max", "900"}), &g, &err) && g.quiet == 30 && g.max_wait == 900);
    CHECK(ParseGate(W({"fight"}), &g, &err) && g.kind == GateKind::When && g.spec == kFightSpec &&
          g.type == "u32" && g.op == ">=" && g.value == 1);
    CHECK(ParseGate(W({"fight", "max", "3000"}), &g, &err) && g.max_wait == 3000);
    CHECK(ParseGate(W({"when", "eboot+0x10->0x8", "u8", "==", "3"}), &g, &err) && g.kind == GateKind::When &&
          g.spec == "eboot+0x10->0x8" && g.type == "u8" && g.op == "==" && g.value == 3);
    CHECK(ParseGate(W({"max", "5"}), &g, &err) && g.kind == GateKind::Plain && g.max_wait == 5);
    // "screen <name>": a When on the pseudo spec "screen:<name>" (the glue asks the menu probe), fires on value 1.
    CHECK(ParseGate(W({"screen", "menu", "max", "600"}), &g, &err) && g.kind == GateKind::When &&
          g.spec == std::string(kScreenSpecPrefix) + "menu" && g.op == "==" && g.value == 1 && g.max_wait == 600);
    CHECK(!ParseGate(W({"screen"}), &g, &err));
    CHECK(!ParseGate(W({"screen", "menu", "fb"}), &g, &err));
    {
        Segment sc;
        CHECK(ParseGate(W({"screen", "charsel"}), &sc.gate, &err));
        CHECK(Arm(sc, 10, 0) == GateResult::Wait);
        CHECK(Poll(sc, 11, 0, 0.0) == GateResult::Wait);
        CHECK(Poll(sc, 12, 0, std::nullopt) == GateResult::Wait);
        CHECK(Poll(sc, 13, 0, 1.0) == GateResult::Fired && sc.zero == 14);
    }
    // eoff (a pointer as an eboot offset) is a known type for "when".
    CHECK(ParseGate(W({"when", "eboot+0x7e7060->0x218->0x0", "eoff", "==", "0x7c1490"}), &g, &err) &&
          g.type == "eoff" && g.value == 0x7c1490);
    CHECK(!ParseGate(W({"quiet"}), &g, &err));
    CHECK(!ParseGate(W({"quiet", "0"}), &g, &err));
    CHECK(!ParseGate(W({"quiet", "x"}), &g, &err));
    CHECK(!ParseGate(W({"when", "a", "u64", "==", "1"}), &g, &err));
    CHECK(!ParseGate(W({"when", "a", "u32", "=", "1"}), &g, &err));
    CHECK(!ParseGate(W({"when", "a", "u32", "==", "x"}), &g, &err));
    CHECK(!ParseGate(W({"soon"}), &g, &err) && !err.empty());
    CHECK(!ParseGate(W({"now", "max", "-1"}), &g, &err));
    CHECK(!ParseGate(W({"now", "extra"}), &g, &err));
    CHECK(Compare(2, ">=", 1) && !Compare(0, ">=", 1) && Compare(1, "==", 1) && Compare(3, "!=", 1) &&
          Compare(0, "<", 1) && Compare(1, "<=", 1) && Compare(2, ">", 1));

    // ---- Arm: now / plain fire at once
    {
        Segment s;
        ParseGate(W({"now"}), &s.gate, &err);
        CHECK(Arm(s, 100, 7) == GateResult::Fired && s.fired && s.zero == 100);
        Segment p;
        CHECK(Arm(p, 50, 0) == GateResult::Fired && p.zero == 50);
    }

    // ---- quiet: needs a read after arming, then Q boundaries without one
    {
        Segment s;
        ParseGate(W({"quiet", "3"}), &s.gate, &err);
        CHECK(Arm(s, 10, 5) == GateResult::Wait && s.armed && !s.fired);
        // No read at all: never fires (the screen has not started loading).
        for (std::uint64_t f = 11; f < 40; ++f) {
            CHECK(Poll(s, f, 5, std::nullopt) == GateResult::Wait);
        }
        // Reads at 40 and 42, then quiet from 43: fires at 42 + 3 = 45.
        CHECK(Poll(s, 40, 9, std::nullopt) == GateResult::Wait);
        CHECK(Poll(s, 41, 9, std::nullopt) == GateResult::Wait);
        CHECK(Poll(s, 42, 12, std::nullopt) == GateResult::Wait); // a read restarts the count
        CHECK(Poll(s, 43, 12, std::nullopt) == GateResult::Wait);
        CHECK(Poll(s, 44, 12, std::nullopt) == GateResult::Wait);
        CHECK(Poll(s, 45, 12, std::nullopt) == GateResult::Fired && s.zero == 45 && !s.timed_out);
        CHECK(Poll(s, 46, 13, std::nullopt) == GateResult::Wait); // fired gates stay fired
        CHECK(s.zero == 45);
    }
    // quiet: a read between arming and the first poll counts.
    {
        Segment s;
        ParseGate(W({"quiet", "2"}), &s.gate, &err);
        Arm(s, 0, 0);
        CHECK(Poll(s, 1, 4, std::nullopt) == GateResult::Wait);
        CHECK(Poll(s, 2, 4, std::nullopt) == GateResult::Wait);
        CHECK(Poll(s, 3, 4, std::nullopt) == GateResult::Fired && s.zero == 3);
    }
    // Poll before Arm does nothing.
    {
        Segment s;
        ParseGate(W({"quiet", "1"}), &s.gate, &err);
        CHECK(Poll(s, 5, 100, std::nullopt) == GateResult::Wait && !s.fired);
    }

    // ---- when / fight: zero = next boundary; unresolved values never match
    {
        Segment s;
        ParseGate(W({"fight"}), &s.gate, &err);
        CHECK(Arm(s, 1000, 0) == GateResult::Wait);
        CHECK(Poll(s, 1001, 0, std::nullopt) == GateResult::Wait);
        CHECK(Poll(s, 1002, 0, 0.0) == GateResult::Wait);
        CHECK(Poll(s, 1003, 0, 3.0) == GateResult::Fired && s.zero == 1004);
    }
    {
        Segment s;
        ParseGate(W({"when", "x", "s32", "<", "0"}), &s.gate, &err);
        Arm(s, 0, 0);
        CHECK(Poll(s, 1, 0, 0.0) == GateResult::Wait);
        CHECK(Poll(s, 2, 0, -1.0) == GateResult::Fired && s.zero == 3);
    }

    // ---- max: timeout fires and is flagged
    {
        Segment s;
        ParseGate(W({"quiet", "30", "max", "5"}), &s.gate, &err);
        Arm(s, 100, 0);
        for (std::uint64_t f = 101; f < 105; ++f) {
            CHECK(Poll(s, f, 0, std::nullopt) == GateResult::Wait);
        }
        CHECK(Poll(s, 105, 0, std::nullopt) == GateResult::TimedOut && s.fired && s.timed_out && s.zero == 105);
    }

    // ---- FramesSince / Superseded
    {
        std::vector<Segment> segs(3);
        CHECK(!FramesSince(segs, 0, 10));
        CHECK(!FramesSince(segs, -1, 10));
        CHECK(!FramesSince(segs, 3, 10));
        Arm(segs[0], 10, 0);
        CHECK(FramesSince(segs, 0, 10) == 0u && FramesSince(segs, 0, 25) == 15u);
        CHECK(!FramesSince(segs, 0, 9));
        CHECK(!Superseded(segs, 0));
        ParseGate(W({"fight"}), &segs[2].gate, &err);
        Arm(segs[2], 20, 0);
        Poll(segs[2], 21, 0, 1.0); // zero 22
        CHECK(!FramesSince(segs, 2, 21));
        CHECK(FramesSince(segs, 2, 22) == 0u);
        CHECK(Superseded(segs, 0) && Superseded(segs, 1) && !Superseded(segs, 2));
    }

    // ---- Binder: frame times bind to the last FRAMEZERO above
    {
        Binder b;
        CHECK(b.Bind() == 0);   // f-line before any FRAMEZERO: segment 0 (old scripts)
        CHECK(b.Open() == 0);   // first FRAMEZERO
        CHECK(b.Bind() == 0);
        CHECK(b.Open() == 1);   // its own f-time was bound (by the caller) before Open
        CHECK(b.Bind() == 1);
        CHECK(b.Open() == 2 && b.Bind() == 2);
    }

    // ---- a menu walk: segment 0 presses DOWN at f30/f60/f90 and arms segment 1 (quiet 5) at f20. The load ends
    // early, so segment 1 fires before f60: the f60/f90 presses of segment 0 must not happen.
    {
        std::vector<Segment> segs(2);
        ParseGate(W({"now"}), &segs[0].gate, &err);
        ParseGate(W({"quiet", "5"}), &segs[1].gate, &err);
        const int presses0[] = {30, 60, 90};
        int pressed0 = 0;
        int seg1_press_frame = -1;
        std::uint64_t reads = 0;
        Arm(segs[0], 0, reads);
        for (std::uint64_t frame = 0; frame < 200; ++frame) {
            if (frame == 35) {
                reads += 3; // the load
            }
            if (segs[1].armed && !segs[1].fired) {
                Poll(segs[1], frame, reads, std::nullopt);
            }
            if (!segs[1].armed && FramesSince(segs, 0, frame).value_or(0) >= 20) {
                Arm(segs[1], frame, reads);
            }
            for (int p : presses0) {
                const auto f = FramesSince(segs, 0, frame);
                if (f && *f == static_cast<std::uint64_t>(p) && !Superseded(segs, 0)) {
                    ++pressed0;
                }
            }
            const auto f1 = FramesSince(segs, 1, frame);
            if (f1 && *f1 == 10) {
                seg1_press_frame = static_cast<int>(frame);
            }
        }
        CHECK(segs[1].fired && segs[1].zero == 40); // read at 35, quiet 5
        CHECK(pressed0 == 1);                       // only f30
        CHECK(seg1_press_frame == 50);
    }

    std::printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
