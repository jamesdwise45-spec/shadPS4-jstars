// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/ping_meter.h: the in-match ping readout's 1 s average, the good / fair / poor cue,
// the text, the offline gate, and the strip's place (inside the safe area, clear of the fight HUD) at 960 x 540,
// 1280 x 720, 1920 x 1080, 4K and odd window shapes. No game, no ImGui.
#include "../ping_meter.h"
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

using namespace JStars::Online::Ping;

int main()
{
    // ---- smoothing: the average of the last second ----
    {
        Meter m;
        CHECK(m.Shown(0.0) == -1);                 // nothing measured yet
        m.Add(0.0, 0.0);                           // the link's "no measure yet"
        m.Add(0.0, -5.0);
        m.Add(0.0, std::numeric_limits<double>::quiet_NaN());
        CHECK(m.Size() == 0 && m.Shown(0.0) == -1);
        m.Add(0.00, 40.0);
        m.Add(0.25, 44.0);
        m.Add(0.50, 50.0);
        m.Add(0.75, 46.0);
        CHECK(m.Shown(0.75) == 45);                // (40+44+50+46)/4
        m.Add(1.10, 60.0);                         // 0.00 leaves the window
        CHECK(m.Shown(1.10) == 50);                // (44+50+46+60)/4
        CHECK(m.Shown(1.30) == 52);                // 0.25 leaves too: (50+46+60)/3 = 52
        CHECK(m.Shown(3.00) == -1);                // a stalled link: no stale number
        // one spike moves a 60-sample second by under 2 ms
        Meter s;
        for (int i = 0; i < 60; ++i) s.Add(10.0 + i / 60.0, i == 30 ? 140.0 : 42.0);
        const int v = s.Shown(10.0 + 59 / 60.0);
        CHECK(v >= 42 && v <= 44);
        // rounding
        Meter r;
        r.Add(0.0, 41.4);
        CHECK(r.Shown(0.0) == 41);
        r.Add(0.1, 41.8);
        CHECK(r.Shown(0.1) == 42);                 // 41.6
        r.Clear();
        CHECK(r.Shown(0.1) == -1);
        // a bound when the clock stalls
        Meter b;
        for (int i = 0; i < 5000; ++i) b.Add(1.0, 30.0);
        CHECK(b.Size() <= 1024 && b.Shown(1.0) == 30);
    }

    // ---- the colour cue ----
    {
        CHECK(TierFor(0) == Tier::Good);
        CHECK(TierFor(59) == Tier::Good);
        CHECK(TierFor(60) == Tier::Fair);
        CHECK(TierFor(119) == Tier::Fair);
        CHECK(TierFor(120) == Tier::Poor);
        CHECK(TierFor(900) == Tier::Poor);
        CHECK(BarsFor(Tier::Good) == 5 && BarsFor(Tier::Fair) == 3 && BarsFor(Tier::Poor) == 1);
        CHECK(ColourFor(Tier::Good) != ColourFor(Tier::Fair));
        CHECK(ColourFor(Tier::Fair) != ColourFor(Tier::Poor));
        CHECK(ColourFor(Tier::Good) == 0xFFFFFFu);  // status_line white
        CHECK(ColourFor(Tier::Fair) == 0xFFD23Au);  // status_warn yellow
    }

    // ---- the text ----
    {
        CHECK(Text(42) == "Ping 42 ms");
        CHECK(Text(0) == "Ping 0 ms");
        CHECK(Text(4321) == "Ping 999 ms");
        CHECK(Text(-3) == "Ping 0 ms");
    }

    // ---- never offline ----
    {
        CHECK(!Visible(false, false, -1));
        CHECK(!Visible(false, true, 42));          // no netplay session (offline): never drawn
        CHECK(!Visible(true, false, 42));          // link not running (ended / not up)
        CHECK(!Visible(true, true, -1));           // no measure yet
        CHECK(Visible(true, true, 0));
        CHECK(Visible(true, true, 42));
    }

    // ---- placement ----
    {
        const float widths[] = {0.0f, 120.0f, 180.0f, kMaxTextW, 2000.0f};
        for (float w : widths) {
            const Box b = StripBox(w);
            CHECK(Inside(b, kSafe));
            for (const Box& k : kKeepOut) CHECK(!Overlaps(b, k));
            CHECK(b.w <= kTextX + kMaxTextW + kTextPadR);
            // the bars frame and the text fit in the strip
            CHECK(kBarsFrame.x >= 0 && kBarsFrame.y >= 0 && kBarsFrame.x1() <= kTextX && kBarsFrame.y1() <= b.h);
            CHECK(kTextSize <= b.h);
        }
        const Box worst = StripBox(kMaxTextW);
        struct Screen { float w, h; } screens[] = {{960, 540}, {1280, 720}, {1920, 1080}, {3840, 2160},
                                                    {2560, 1080}, {1280, 1024}, {800, 600}};
        for (const auto& sc : screens) {
            const Box s = ToScreen(worst, sc.w, sc.h);
            const Box safe = ToScreen(kSafe, sc.w, sc.h);
            CHECK(Inside(s, safe));
            CHECK(s.x >= 0 && s.y >= 0 && s.x1() <= sc.w && s.y1() <= sc.h);
            for (const Box& k : kKeepOut) CHECK(!Overlaps(s, ToScreen(k, sc.w, sc.h)));
        }
        // 960 x 540: still readable (text >= 12 px) and no taller than the gap above the team bars
        {
            const float k = 960.0f / kDesignW;
            CHECK(kTextSize * k >= 12.0f);
            const Box s = ToScreen(worst, 960, 540);
            CHECK(s.y1() <= ToScreen(kKeepOut[0], 960, 540).y);
            CHECK(std::fabs(s.h - kStripH * 0.5f) < 0.01f);
        }
        // 4K: exactly twice the 1080p strip, same place
        {
            const Box a = ToScreen(worst, 1920, 1080), b = ToScreen(worst, 3840, 2160);
            CHECK(std::fabs(b.x - 2 * a.x) < 0.01f && std::fabs(b.y - 2 * a.y) < 0.01f);
            CHECK(std::fabs(b.w - 2 * a.w) < 0.01f && std::fabs(b.h - 2 * a.h) < 0.01f);
        }
    }

    std::printf("ping_meter_test: %d checks, %d failed\n", checks, fails);
    return fails || checks == 0 ? 1 : 0;
}
