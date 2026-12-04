// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// autostart_core_test.cpp -- the linked autostart's route over a toy front end that behaves like the game's: logos and
// an opening movie (skippable by a press after a while), loads with guest file reads, fade-ins that drop early presses,
// a main menu and the Free Battle dialog with cursors, screens off the route, character select with "2P join".
// Two Routes (host = player 1, joiner = player 2) feed ONE toy game through a link of `delay` boundaries, as the
// netplay input stream does on both PCs. Checked:
//   * probe mode reaches character select with player 2 joined and hands over, with and without a cursor probe;
//   * a press the game drops (fade, a lost press) is repeated; a screen off the route is backed out of;
//   * nothing is pressed on a screen that is not ready, and no press of one screen lands on the next;
//   * the joiner never navigates; masks stay on until Done / Failed; give-ups (timeout, stuck) unmask;
//   * timeline mode (no probe) reaches character select on the same toy game;
//   * no boot tap during the logos (a tap there keeps them up, as in the game) until the second HideSplashScreen, or
//     `boot_quiet_cap` boundaries without one;
//   * ParseTarget.

#include <cstdio>
#include <deque>
#include <string>

#include "jstars/net/autostart_core.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
using namespace JStars::Net::Autostart;
using MenuProbe::Screen;

namespace {

// ---- toy front end ---------------------------------------------------------------------------------------------

struct ToyOptions {
    int logos = 600;          // boundaries of logos (no skip)
    bool press_holds_logos = true; // a Cross during the logos starts them over (the game: taps kept them up, 1155
                                   // boundaries instead of ~600, pairs 20261204-133720 ff.)
    bool splash_calls = true; // the game calls HideSplashScreen at boot and when the logos end (false: never)
    int movie = 1000;         // opening movie; a P1 press skips it after `movie_skip_after`
    int movie_skip_after = 60;
    bool movie_skippable = true;
    int load = 50;            // each load: a file read every 4 boundaries
    int fade = 40;            // fade-in: presses dropped
    int drop_first_title = 0; // the first N accepted-looking presses on Title are lost
    bool menu_wraps = false;
    int menu_items = 7;
    bool start_cursor_1 = false; // main menu opens with the cursor on item 1 (remembered cursor)
    int save_deaf = 0;           // save screen: reads ready, but presses before this many boundaries are lost
                                 // (the "loaded" dialog comes up later; pair 20261204-123010)
    bool new_save = false;       // no save: the save screen is "create save data?" (Yes / No, cursor on No); Cross
                                 // on No goes back to "Press any button", Yes saves and shows an OK dialog
    bool left_works = true;      // false: the cursor never reaches Yes (the prompt keeps coming back)
    int yes_settle = 50;         // the cursor reaches Yes this many boundaries after the Left (a Cross before that is No;
                                 // pair 9155107: Cross 20 boundaries after the Left was No)
    int save_write = 0;          // > 0: Yes goes back to "Press any button" while the save is written for this many
                                 // boundaries; a Cross there before that cancels it and the prompt comes back
                                 // (pairs 20261204-152035 / 153602)
};

struct Toy {
    enum class S { Logos, Movie, Load, Title, Press, Save, Menu, Fb, Charsel, Other };
    ToyOptions o;
    S s = S::Logos;
    S after_load = S::Title;
    int t = 0;           // boundaries on this state
    int cursor = 0;
    int save_cursor = 1;      // new-save prompt: 0 Yes, 1 No
    int left_t = -1;          // the boundary (t) the Left was taken
    bool save_created = false;
    bool save_pending = false; // save_write: Yes taken, the save not written yet
    int save_prompts = 0;
    bool p2_joined = false;
    uint64_t reads = 0;
    uint32_t splash_hides = 0;
    int logo_presses = 0;     // Cross presses the logos saw
    uint16_t prev1 = 0, prev2 = 0;
    int dropped = 0;
    int dropped_join = 0;
    int presses_not_ready = 0; // presses made on a screen still fading in (the route must not make them)
    int other_visits = 0;
    S other_from = S::Menu;
    std::string history;

    void Go(S n) {
        s = n;
        t = 0;
        history += Name(n);
        history += ' ';
    }
    void Load(S n) {
        after_load = n;
        Go(S::Load);
    }
    static const char* Name(S n) {
        switch (n) {
        case S::Logos: return "logos";
        case S::Movie: return "movie";
        case S::Load: return "load";
        case S::Title: return "title";
        case S::Press: return "press";
        case S::Save: return "save";
        case S::Menu: return "menu";
        case S::Fb: return "fb";
        case S::Charsel: return "charsel";
        case S::Other: return "other";
        }
        return "?";
    }
    bool Ready() const {
        return s != S::Logos && s != S::Movie && s != S::Load && t >= o.fade;
    }
    // One boundary with both players' inputs (as the link delivers them).
    void Tick(uint16_t p1, uint16_t p2) {
        const uint16_t e1 = p1 & ~prev1, e2 = p2 & ~prev2;
        prev1 = p1;
        prev2 = p2;
        ++t;
        const bool menu_screen = s != S::Logos && s != S::Movie && s != S::Load;
        if (menu_screen && !Ready() && (e1 | e2) != 0) {
            ++presses_not_ready;
        }
        switch (s) {
        case S::Logos:
            if (t % 8 == 0) ++reads;
            if (t == 1 && o.splash_calls && splash_hides == 0) splash_hides = 1; // the copyright screen ends
            if (e1 & kCross) {
                ++logo_presses;
                if (o.press_holds_logos) t = 0;
            }
            if (t >= o.logos) {
                if (o.splash_calls) splash_hides = 2;
                Go(S::Movie);
            }
            break;
        case S::Movie:
            if (t % 8 == 0) ++reads; // streaming
            if (t >= o.movie || (o.movie_skippable && t >= o.movie_skip_after && (e1 & kCross))) Load(S::Title);
            break;
        case S::Load:
            if (t % 4 == 0) ++reads;
            if (t >= o.load) {
                Go(after_load);
                if (after_load == S::Menu) cursor = o.start_cursor_1 ? 1 : 0;
                if (after_load == S::Fb) cursor = 0;
            }
            break;
        case S::Title:
            if (Ready() && (e1 & kCross)) {
                if (dropped < o.drop_first_title) { ++dropped; break; }
                Load(S::Press);
            }
            break;
        case S::Press:
            if (save_pending && t >= o.save_write) {
                save_pending = false;
                save_created = true;
            }
            if (Ready() && (e1 & kCross)) {
                save_pending = false;
                save_cursor = 1;
                left_t = -1;
                if (o.new_save && !save_created) ++save_prompts;
                Load(S::Save);
            }
            break;
        case S::Save:
            if (!Ready() || t < o.save_deaf) break;
            if (o.new_save && !save_created) {
                if ((e1 & kLeft) && o.left_works && left_t < 0) left_t = t;
                if (left_t >= 0 && t - left_t >= o.yes_settle) save_cursor = 0;
                if (e1 & kCross) {
                    if (save_cursor == 0 && o.save_write > 0) {
                        save_pending = true;
                        Load(S::Press); // the game's own order: "Press any button" while the save is written
                    } else if (save_cursor == 0) {
                        save_created = true;
                        Load(S::Save); // "saving", then the "save data created" OK
                    } else {
                        Load(S::Press);
                    }
                }
            } else if (e1 & kCross) {
                Load(S::Menu);
            }
            break;
        case S::Menu:
            if (!Ready()) break;
            if (e1 & kDown) cursor = o.menu_wraps ? (cursor + 1) % o.menu_items : std::min(cursor + 1, o.menu_items - 1);
            if (e1 & kUp) cursor = std::max(cursor - 1, 0);
            if (e1 & kCross) {
                if (cursor == 3) Load(S::Fb);
                else { other_from = S::Menu; ++other_visits; Load(S::Other); }
            }
            break;
        case S::Fb:
            if (!Ready()) break;
            if (e1 & kDown) cursor = std::min(cursor + 1, 1);
            if (e1 & kUp) cursor = std::max(cursor - 1, 0);
            if (e1 & kCross) {
                if (cursor == 1) Load(S::Charsel);
                else { other_from = S::Fb; ++other_visits; Load(S::Other); }
            }
            break;
        case S::Other:
            if (Ready() && (e1 & kCircle)) Load(other_from);
            break;
        case S::Charsel:
            if (Ready() && (e2 & kCross)) {
                if (dropped_join < drop_first_join) { ++dropped_join; break; }
                p2_joined = true;
            }
            break;
        }
    }
    bool join_probe = true;
    int drop_first_join = 0;
    MenuProbe::Reading Probe(bool cursor_probe) const {
        MenuProbe::Reading r;
        switch (s) {
        case S::Title: r.screen = Screen::Title; break;
        case S::Press: r.screen = Screen::Press; break;
        case S::Save: r.screen = Screen::Save; break;
        case S::Menu: r.screen = Screen::Menu; break;
        case S::Fb: r.screen = Screen::Fb; break;
        case S::Charsel: r.screen = Screen::Charsel; break;
        default: r.screen = Screen::Unknown; break;
        }
        r.ready = Ready();
        if (cursor_probe && (s == S::Menu || s == S::Fb)) r.cursor = cursor;
        if (join_probe && s == S::Charsel) r.joined = p2_joined;
        return r;
    }
};

struct Result {
    bool host_done = false, join_done = false;
    bool host_failed = false, join_failed = false;
    uint64_t done_at = 0;
    bool joined = false;
    bool join_navigated = false;      // the joiner pressed anything before character select
    bool mask_dropped_early = false;  // a route unmasked while still running
    int presses_not_ready = 0;
    int other_visits = 0;
    int logo_presses = 0;
    int64_t first_tap = -1; // the host's first press
    std::string history, fail;
};

Result Run(const ToyOptions& to, bool probe, bool cursor_probe, int delay = 4, int64_t limit = 20000,
           Tuning tune = {}, bool join_probe = true, int drop_first_join = 0) {
    Toy g;
    g.o = to;
    g.join_probe = join_probe;
    g.drop_first_join = drop_first_join;
    MenuProbe::Config cfg; // targets 3 / 1 by default
    Route host(Role::Host, probe, cfg, tune), join(Role::Join, probe, cfg, tune);
    std::deque<uint16_t> q1(delay, 0), q2(delay, 0); // the link's input delay
    Result r;
    for (int64_t b = 0; b < limit; ++b) {
        Observation ob;
        ob.boundary = static_cast<uint64_t>(b);
        ob.file_reads = g.reads;
        ob.splash_hides = g.splash_hides;
        ob.reading = g.Probe(cursor_probe);
        const Output oh = host.Step(ob);
        if (oh.buttons != 0 && r.first_tap < 0) r.first_tap = b;
        const Output oj = join.Step(ob);
        if (oj.buttons != 0 && g.s != Toy::S::Charsel) r.join_navigated = true;
        if ((!oh.mask && !host.Finished()) || (!oj.mask && !join.Finished())) r.mask_dropped_early = true;
        q1.push_back(oh.buttons);
        q2.push_back(oj.buttons);
        g.Tick(q1.front(), q2.front());
        q1.pop_front();
        q2.pop_front();
        if (host.Finished() && join.Finished()) {
            r.done_at = static_cast<uint64_t>(b);
            break;
        }
    }
    r.host_done = host.GetPhase() == Phase::Done;
    r.join_done = join.GetPhase() == Phase::Done;
    r.host_failed = host.GetPhase() == Phase::Failed;
    r.join_failed = join.GetPhase() == Phase::Failed;
    r.fail = host.FailReason() + "|" + join.FailReason();
    r.joined = g.p2_joined;
    r.presses_not_ready = g.presses_not_ready;
    r.other_visits = g.other_visits;
    r.logo_presses = g.logo_presses;
    r.history = g.history;
    return r;
}

void ExpectCharsel(const Result& r, const char* what) {
    CHECK(r.host_done && r.join_done, "%s: both done (fail: %s; screens: %s)", what, r.fail.c_str(),
          r.history.c_str());
    CHECK(r.joined, "%s: player 2 joined on character select", what);
    CHECK(!r.join_navigated, "%s: the joiner never navigates", what);
    CHECK(!r.mask_dropped_early, "%s: pads masked until the route ends", what);
}

void TestParseTarget() {
    Target t;
    CHECK(ParseTarget(nullptr, &t) && t == Target::Off, "unset");
    CHECK(ParseTarget("", &t) && t == Target::Off, "empty");
    CHECK(ParseTarget("0", &t) && t == Target::Off, "0");
    CHECK(ParseTarget("off", &t) && t == Target::Off, "off");
    CHECK(ParseTarget("charsel", &t) && t == Target::Charsel, "charsel");
    CHECK(!ParseTarget("fight", &t) && t == Target::Off, "unknown -> off, false");
}

void TestProbeBasic() {
    for (int cursor = 0; cursor < 2; ++cursor) {
        for (int delay : {0, 2, 8}) {
            const Result r = Run(ToyOptions{}, true, cursor == 1, delay);
            char what[64];
            std::snprintf(what, sizeof(what), "probe cursor=%d delay=%d", cursor, delay);
            ExpectCharsel(r, what);
            CHECK(r.presses_not_ready == 0, "%s: no press while a screen fades in (%d)", what, r.presses_not_ready);
            CHECK(r.other_visits == 0, "%s: never off the route", what);
            RESULT(what, "%llu", static_cast<unsigned long long>(r.done_at));
        }
    }
}

void TestProbeSkipsMovie() {
    ToyOptions o;
    const Result skip = Run(o, true, true);
    o.movie_skippable = false;
    const Result noskip = Run(o, true, true);
    ExpectCharsel(skip, "movie skippable");
    ExpectCharsel(noskip, "movie not skippable");
    CHECK(skip.done_at + 800 < noskip.done_at, "boot taps skip the movie (%llu vs %llu)",
          static_cast<unsigned long long>(skip.done_at), static_cast<unsigned long long>(noskip.done_at));
}

void TestProbeLostPress() {
    ToyOptions o;
    o.drop_first_title = 2;
    const Result r = Run(o, true, true);
    ExpectCharsel(r, "two lost title presses");
    o.drop_first_title = 50; // never reacts
    const Result f = Run(o, true, true);
    CHECK(f.host_failed, "host gives up on a dead screen (%s)", f.fail.c_str());
    CHECK(f.join_failed, "the joiner gives up too (its own timeout)");
    CHECK(f.host_failed && f.fail.find("title") != std::string::npos, "reason names the screen: %s", f.fail.c_str());
}

void TestProbeCursor() {
    ToyOptions o;
    o.start_cursor_1 = true; // remembered cursor: counted moves overshoot, the cursor probe does not
    const Result with = Run(o, true, true);
    ExpectCharsel(with, "cursor probe, cursor starts on 1");
    CHECK(with.other_visits == 0, "cursor probe: straight to Free Battle");
    // Without a cursor probe the 3 counted DOWNs land on item 4: the route sees a screen off the route, backs out
    // with Circle, then counts again from wherever the game left the cursor. It must at least not hang and must
    // hand over (Done or Failed) within the timeout.
    Tuning t;
    t.timeout = 20000;
    const Result without = Run(o, true, false, 4, 30000, t);
    CHECK((without.host_done || without.host_failed), "no cursor probe: route ends (%s)", without.history.c_str());
    CHECK(without.other_visits >= 1, "no cursor probe: went off the route once");
}

void TestProbeJoin() {
    const Result lost = Run(ToyOptions{}, true, true, 4, 20000, Tuning{}, true, 2);
    ExpectCharsel(lost, "two lost join presses (joined probe)");
    const Result noprobe = Run(ToyOptions{}, true, true, 4, 20000, Tuning{}, false, 0);
    ExpectCharsel(noprobe, "no joined probe: one join press, hand over after a while");
    const Result noprobe_lost = Run(ToyOptions{}, true, true, 4, 20000, Tuning{}, false, 1);
    CHECK(noprobe_lost.host_done && noprobe_lost.join_done && !noprobe_lost.joined,
          "no joined probe, join lost: still hands over (player 2 joins by hand)");
    // With the probe, the joined state ends the route early on both PCs.
    CHECK(lost.done_at > 0, "joined probe: done");
}

void TestSaveRetry() {
    // The save screen takes its press late: the short save retry gets through sooner than the general one, and the
    // repeat never reaches the main menu (no press while it fades in, never off the route).
    ToyOptions o;
    o.save_deaf = 100;
    const Result fast = Run(o, true, true);
    ExpectCharsel(fast, "save takes input late");
    CHECK(fast.presses_not_ready == 0 && fast.other_visits == 0, "save repeat stays on the save screen (%d, %d)",
          fast.presses_not_ready, fast.other_visits);
    Tuning slow_t;
    slow_t.retry_save = slow_t.retry;
    const Result slow = Run(o, true, true, 4, 20000, slow_t);
    ExpectCharsel(slow, "save takes input late, general retry");
    CHECK(fast.done_at <= slow.done_at, "the save retry never costs time (%llu vs %llu)",
          static_cast<unsigned long long>(fast.done_at), static_cast<unsigned long long>(slow.done_at));
    // a save screen that takes the first press: no repeat at all
    const Result first = Run(ToyOptions{}, true, true);
    ExpectCharsel(first, "save takes the first press");
    CHECK(first.history.find("save load menu") != std::string::npos, "one save visit (%s)", first.history.c_str());
    // longer fades and the link's delays (up to 8 boundaries = 4 frames; the tester profile caps it at 2 frames)
    // still never press on a fading screen. (At 16 boundaries one press lands on a fading screen with the old
    // tuning as well: the route's press reaches the game after the screen it was meant for.)
    for (int delay : {0, 4, 8}) {
        ToyOptions d = o;
        d.fade = 60;
        const Result r = Run(d, true, true, delay);
        char what[64];
        std::snprintf(what, sizeof(what), "save deaf, fade 60, delay=%d", delay);
        ExpectCharsel(r, what);
        CHECK(r.presses_not_ready == 0 && r.other_visits == 0, "%s: clean (%d, %d, %s)", what, r.presses_not_ready,
              r.other_visits, r.history.c_str());
    }
}

void TestNewSavePrompt() {
    // no save on either PC (-Save none, or a host blob neither PC got): "create save data?" with the cursor on No.
    // The route picks Yes and reaches character select; pair 20261204-14xxxx looped on No until the timeout.
    for (int deaf : {0, 100}) {
        ToyOptions o;
        o.new_save = true;
        o.save_deaf = deaf;
        const Result r = Run(o, true, true);
        char what[64];
        std::snprintf(what, sizeof(what), "new-save prompt, deaf %d", deaf);
        ExpectCharsel(r, what);
        CHECK(r.history.find("save load press") == std::string::npos, "%s: never No (%s)", what, r.history.c_str());
        CHECK(r.presses_not_ready == 0 && r.other_visits == 0, "%s: clean (%d, %d)", what, r.presses_not_ready,
              r.other_visits);
    }
    // a cursor that reaches Yes slowly (yes_settle): the route's wait still covers it; a route that pressed Cross 20
    // boundaries after the Left (094bc6b) does not
    {
        ToyOptions o;
        o.new_save = true;
        o.yes_settle = 60;
        ExpectCharsel(Run(o, true, true), "new-save prompt, slow cursor");
        Tuning quick;
        quick.save_yes_frames = 10;
        const Result r = Run(o, true, true, 4, 20000, quick);
        CHECK(r.host_failed && r.fail.find("keeps asking") != std::string::npos, "too quick a Cross lands on No (%s)",
              r.fail.c_str());
    }
    // Yes goes back to "Press any button" while the save is written (the real game): the route leaves that screen
    // alone until the save exists; a route that pressed Cross there at once (27e0ed6) never gets a save
    {
        ToyOptions o;
        o.new_save = true;
        o.save_write = 150;
        ExpectCharsel(Run(o, true, true), "new-save prompt, save written behind Press any button");
        Tuning eager;
        eager.save_settle_frames = 0;
        const Result r = Run(o, true, true, 4, 20000, eager);
        CHECK(r.host_failed && r.fail.find("keeps asking") != std::string::npos,
              "a Cross on Press any button before the save is written cancels it (%s)", r.fail.c_str());
    }
    // the prompt keeps coming back (Yes never taken): give up after the second return, long before the timeout
    ToyOptions o;
    o.new_save = true;
    o.left_works = false;
    const Result r = Run(o, true, true);
    CHECK(r.host_failed && r.fail.find("keeps asking to create save data") != std::string::npos,
          "a prompt that keeps coming back gives up with the reason (%s)", r.fail.c_str());
    CHECK(r.done_at == 0 || r.done_at < 6000, "gives up early");
    CHECK(!r.joined, "never reached character select");
    // with a save: one save visit, Left does nothing there
    const Result loaded = Run(ToyOptions{}, true, true);
    ExpectCharsel(loaded, "loaded save, Left first");
}

void TestProbeTimeout() {
    ToyOptions o;
    o.logos = 100000; // never leaves the logos
    Tuning t;
    t.timeout = 3000;
    const Result r = Run(o, true, true, 4, 5000, t);
    CHECK(r.host_failed && r.join_failed, "timeout: both give up");
    CHECK(!r.mask_dropped_early, "masks until the give-up");
}

void TestTimeline() {
    for (int delay : {0, 4, 8}) {
        // The timeline's two logo taps (frames 150 / 240) did not hold the game's logos up (pad-script runs end them
        // at ~300 frames), so this toy lets the logos ignore presses.
        ToyOptions o;
        o.press_holds_logos = false;
        const Result r = Run(o, false, false, delay, 30000);
        char what[64];
        std::snprintf(what, sizeof(what), "timeline delay=%d", delay);
        ExpectCharsel(r, what);
        CHECK(r.other_visits == 0, "%s: never off the route (%s)", what, r.history.c_str());
        RESULT(what, "%llu", static_cast<unsigned long long>(r.done_at));
    }
}

// The logo phase: no tap until the game has hidden its splash screen twice; else after boot_quiet_cap boundaries.
void TestBootWaitsForLogos() {
    {
        const Result r = Run(ToyOptions{}, true, true);
        ExpectCharsel(r, "logos held by taps");
        CHECK(r.logo_presses == 0, "no tap during the logos (%d)", r.logo_presses);
        CHECK(r.first_tap >= 600, "first tap after the logos: %lld", static_cast<long long>(r.first_tap));
        CHECK(r.done_at < 2600, "character select soon after the logos: %llu",
              static_cast<unsigned long long>(r.done_at));
    }
    {
        // A game build that never calls HideSplashScreen twice: the taps start at boot_quiet_cap.
        ToyOptions o;
        o.splash_calls = false;
        o.press_holds_logos = false;
        const Result r = Run(o, true, true);
        ExpectCharsel(r, "no splash calls");
        CHECK(r.first_tap >= 900 && r.first_tap < 960, "first tap at the cap: %lld",
              static_cast<long long>(r.first_tap));
    }
    {
        // Route alone on an unknown screen: no tap while splash_hides < 2; then one tap, and the next after
        // boot_tap_every.
        MenuProbe::Config cfg;
        Route rt(Role::Host, true, cfg);
        Observation ob;
        bool early = false;
        for (uint64_t b = 0; b < 300; ++b) {
            ob.boundary = b;
            ob.splash_hides = b < 100 ? 0 : 1;
            early = early || rt.Step(ob).buttons != 0;
        }
        CHECK(!early, "no tap with fewer than two splash hides");
        ob.splash_hides = 2;
        int64_t taps[2] = {-1, -1};
        int n = 0;
        uint16_t prev = 0;
        for (uint64_t b = 300; b < 400 && n < 2; ++b) {
            ob.boundary = b;
            const uint16_t btn = rt.Step(ob).buttons;
            if ((btn & kCross) && !(prev & kCross)) taps[n++] = static_cast<int64_t>(b);
            prev = btn;
        }
        CHECK(taps[0] == 300 && taps[1] == 360, "taps once the logos are over: %lld, %lld",
              static_cast<long long>(taps[0]), static_cast<long long>(taps[1]));
        // The joiner never taps.
        Route jr(Role::Join, true, cfg);
        bool jtap = false;
        for (uint64_t b = 0; b < 1200; ++b) {
            ob.boundary = b;
            jtap = jtap || jr.Step(ob).buttons != 0;
        }
        CHECK(!jtap, "the joiner never taps at boot");
    }
}

void TestFinishedIsQuiet() {
    MenuProbe::Config cfg;
    Tuning t;
    t.timeout = 10;
    Route rt(Role::Host, true, cfg, t);
    Observation ob;
    for (uint64_t b = 0; b < 20; ++b) {
        ob.boundary = b;
        rt.Step(ob);
    }
    CHECK(rt.GetPhase() == Phase::Failed, "failed after timeout");
    ob.boundary = 21;
    const Output o = rt.Step(ob);
    CHECK(o.buttons == 0 && !o.mask && o.event.empty(), "a finished route presses nothing and masks nothing");
    CHECK(std::string(StepText(6)) == "Opening character select", "step text");
    CHECK(std::string(PhaseName(Phase::Charsel)) == "charsel", "phase name");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestParseTarget();
    TestProbeBasic();
    TestProbeSkipsMovie();
    TestProbeLostPress();
    TestProbeCursor();
    TestProbeJoin();
    TestSaveRetry();
    TestNewSavePrompt();
    TestProbeTimeout();
    TestTimeline();
    TestBootWaitsForLogos();
    TestFinishedIsQuiet();
    return Check::Finish("autostart_core_test");
}
