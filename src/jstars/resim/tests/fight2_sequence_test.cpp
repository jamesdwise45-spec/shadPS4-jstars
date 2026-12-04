// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// fight2_sequence_test.cpp -- host test of the two-fight sequence (fight 1 -> results -> character select ->
// fight 2) for the fight-clock owner finder (jstars/m0/fight_root.h) and the fight clock (jstars/resim/fight_clock.h).
//
// Run 20261204-165922: after fight 1 the documented timer path stayed stale, the timer never moved again, so the
// lockstep -> resim gate never opened in fight 2 (one configuration only). Checked here on fake guest memory:
// - fight 1: the path and the scene candidates find the same owner; the clock is the timer; running, configure 1
// - fight end: the timer stops -> drain; results: no configure while the fighters pose
// - character select: scene change, no fighters -> not running
// - fight 2 with the scene owner present: the new owner is found (the stale path is not used); configure 2
// - fight 2 with no valid candidate but stale path objects that still carry their vtables: the frozen timer is never
//   proven, the fighters' motion decides; configure 2 still happens, and the drain comes from the scene change
// - both "copies" (same fake memory) take every decision at the same frame.

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "jstars/m0/fight_root.h"
#include "jstars/resim/fight_clock.h"

using namespace JStars;
namespace FR = M0::FightRoot;
using Resim::FightClock;

static int fails = 0, checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++fails;                                                                                                   \
        }                                                                                                              \
    } while (0)

constexpr uint64_t kEboot = 0x40000000ull;

struct Mem {
    std::map<uint64_t, uint64_t> w;
    bool Read(uint64_t a, uint64_t* v) const {
        auto it = w.find(a);
        *v = it == w.end() ? 0 : it->second;
        return true;
    }
    void Owner(uint64_t t, uint64_t timer, uint64_t rng) {
        w[t + FR::kTimer] = timer;
        w[timer] = kEboot + FR::kTimerVt;
        w[t + FR::kRng] = rng;
        w[rng] = kEboot + FR::kRngVt;
    }
    // documented path eboot+0x7f1bd0 -> P; P+0xf0 -> Q; Q+0x10 -> R; R+0x10 -> S; S+0x188 -> T
    void Path(uint64_t base, uint64_t t) {
        const uint64_t p = base, q = base + 0x1000, r = base + 0x2000, s = base + 0x3000;
        w[kEboot + FR::kPathBase] = p;
        w[p + 0xf0] = q;
        w[q + 0x10] = r;
        w[r + 0x10] = s;
        w[s + FR::kOwner] = t;
    }
    void Scene(uint64_t scene, uint64_t vt, uint64_t t) {
        const uint64_t mgr = 0x20f000000ull;
        w[kEboot + FR::kSceneManager] = mgr;
        w[mgr + FR::kSceneObject] = scene;
        w[mgr + FR::kSceneId] = 7;
        w[scene] = kEboot + vt;
        if (t != 0) {
            w[scene + FR::kOwner] = t;
        } else {
            w.erase(scene + FR::kOwner);
        }
    }
};

static bool Find(const Mem& m, FR::Result* r) {
    return FR::Find([&m](uint64_t a, uint64_t* v) { return m.Read(a, v); }, kEboot, r);
}

static void TestFinder() {
    // fight 1: path and scene point at the same owner; the scene candidate is tried first
    Mem m;
    const uint64_t t1 = 0x20f800000ull;
    m.Owner(t1, 0x20f865ec0ull, 0x20f52d268ull);
    m.Path(0x20f100000ull, t1);
    m.Scene(0x20f472a60ull, 0x7d0000, t1);
    FR::Result r;
    CHECK(Find(m, &r) && r.owner == t1 && r.source == FR::Source::Scene);
    // no scene owner: the path finds it
    m.Scene(0x20f472a60ull, 0x7d0000, 0);
    CHECK(Find(m, &r) && r.owner == t1 && r.source == FR::Source::Path);
    // fight 1's objects freed and overwritten (the timer slot now holds 0x3f770000): nothing valid
    m.w[0x20f865ec0ull] = 0x3f770000ull;
    CHECK(!Find(m, &r) && r.owner == 0 && r.source == FR::Source::None);
    // fight 2: a new owner hangs off the scene object; the stale path is ignored
    const uint64_t t2 = 0x20fa00000ull;
    m.Owner(t2, 0x20fa10000ull, 0x20fa20000ull);
    m.Scene(0x20f472a60ull, 0x7d0000, t2);
    CHECK(Find(m, &r) && r.owner == t2 && r.source == FR::Source::Scene);
    // fight 2 elsewhere in the list: node R -> next node (+0x0) whose +0x10 object owns t2
    {
        Mem l;
        l.Owner(t2, 0x20fa10000ull, 0x20fa20000ull);
        l.Path(0x20f100000ull, 0x20f700000ull); // documented position: no valid owner
        const uint64_t r0 = 0x20f100000ull + 0x2000, n1 = 0x20f200000ull, s1 = 0x20f300000ull;
        l.w[r0 + 0x0] = n1;
        l.w[n1 + 0x10] = s1;
        l.w[s1 + FR::kOwner] = t2;
        CHECK(Find(l, &r) && r.owner == t2 && r.source == FR::Source::List && r.step == 0);
        // a cycle back to the start ends the walk
        l.w[s1 + FR::kOwner] = 0;
        l.w[n1 + 0x0] = r0;
        CHECK(!Find(l, &r));
    }
    // a garbage pointer in the path (above 2^40): no fault in the finder itself, nothing found
    {
        Mem g;
        g.w[kEboot + FR::kPathBase] = 0x10000000123ull;
        CHECK(!Find(g, &r));
    }
    // the prefix split used by M0::ResolveSpec
    std::string_view rest;
    CHECK(FR::SplitPrefixed("eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x80->0x30", &rest) && rest == "->0x80->0x30");
    CHECK(!FR::SplitPrefixed("eboot+0x7f1bd0->0xf0->0x10->0x10->0x1880->0x80", &rest));
    CHECK(!FR::SplitPrefixed("eboot+0x7e5bb8->0x0", &rest));
    const std::vector<uint64_t> hops = {0xf0, 0x10, 0x10, 0x188, 0x80, 0x30};
    CHECK(FR::HasPrefix("eboot", FR::kPathBase, hops));
    CHECK(!FR::HasPrefix("eboot", FR::kPathBase, std::vector<uint64_t>{0xf0, 0x10, 0x10, 0x188}));
    CHECK(!FR::HasPrefix("libc", FR::kPathBase, hops));
}

// ---- the two-fight sequence through the fight clock ---------------------------------------------------------------

struct Copy {
    FightClock clock;
    int configs = 0, drains = 0;
    bool resim = false;
    uint64_t mark = 0;
    std::vector<std::string> events;

    // One frame: lockstep tries to configure every 30 frames when the clock runs (and the fight-clock require entry
    // holds, as Rewind::ResolveRegion: elapsed != 0, and the timer proven or the fighters moving); resim drains on a
    // stopped clock (60) or a scene change, checked every 30 frames.
    void Frame(uint64_t f, uint64_t timer, uint32_t elapsed, uint64_t motion, uint64_t scene, bool battle) {
        clock.Update(timer, motion, scene);
        if (f % 30 != 0) {
            return;
        }
        if (!resim) {
            const bool require = battle && elapsed != 0 && (clock.timer_proven || clock.motion_still < 4);
            if (clock.Running(4) && require) {
                resim = true;
                ++configs;
                mark = clock.scene_changes;
                events.push_back("configure@" + std::to_string(f) + (clock.UsesTimer() ? ":timer" : ":motion"));
            }
        } else if (clock.Stopped(60) || clock.SceneChangedSince(mark) || !battle) {
            resim = false;
            ++drains;
            events.push_back("drain@" + std::to_string(f));
        }
    }
};

static uint64_t H(uint64_t x) {
    return (x * 0x9e3779b97f4a7c15ull) | 1;
}

static void RunSequence(bool fight2_timer_found) {
    Copy a, b;
    const uint64_t kBattle = 0x5'007d0000ull, kCharsel = 0x5'007be340ull, kLoader = 0x0'007da4f0ull;
    uint64_t f = 0;
    auto both = [&](uint64_t timer, uint32_t elapsed, uint64_t motion, uint64_t scene, bool battle) {
        ++f;
        a.Frame(f, timer, elapsed, motion, scene, battle);
        b.Frame(f, timer, elapsed, motion, scene, battle);
    };
    // character select, loading
    for (int i = 0; i < 300; ++i) both(0, 0, 0, kCharsel, false);
    for (int i = 0; i < 300; ++i) both(0, 0, 0, kLoader, false);
    // fight 1 intro: battle scene, fighters animate, the timer exists but does not count yet
    for (int i = 0; i < 400; ++i) both(H(1000), 0, H(i), kBattle, true);
    CHECK(a.configs == 0);
    // fight 1: the timer counts
    for (int i = 0; i < 3000; ++i) both(H(2000 + i), uint32_t(i + 1), H(5000 + i), kBattle, true);
    CHECK(a.configs == 1 && a.resim);
    CHECK(!a.events.empty() && a.events[0].find(":timer") != std::string::npos);
    // fight end: the clock stops, the fighters pose on the results screen
    const uint64_t frozen = H(4999);
    for (int i = 0; i < 600; ++i) both(frozen, 3000, H(9000 + i), kBattle, true);
    CHECK(!a.resim && a.drains == 1);
    CHECK(a.configs == 1); // no configuration while the fighters pose: the proven timer stands still
    // results -> character select (the timer path stays stale: same frozen hash), loading
    for (int i = 0; i < 600; ++i) both(frozen, 3000, 0, kCharsel, false);
    for (int i = 0; i < 300; ++i) both(frozen, 3000, 0, kLoader, false);
    CHECK(a.configs == 1);
    // fight 2 intro
    for (int i = 0; i < 400; ++i) both(fight2_timer_found ? H(7000) : frozen, fight2_timer_found ? 0 : 3000,
                                       H(20000 + i), kBattle, true);
    if (fight2_timer_found) {
        CHECK(a.configs == 1); // a found timer at 0 elapsed holds the intro back, as in fight 1
    }
    // fight 2
    for (int i = 0; i < 3000; ++i) {
        both(fight2_timer_found ? H(30000 + i) : frozen, fight2_timer_found ? uint32_t(i + 1) : 3000, H(40000 + i),
             kBattle, true);
    }
    CHECK(a.configs == 2 && a.resim); // fight 2 re-found: two configurations
    CHECK(a.clock.UsesTimer() == fight2_timer_found);
    // fight 2 ends, back to character select
    for (int i = 0; i < 300; ++i) both(fight2_timer_found ? H(32999) : frozen, 3000, 0, kCharsel, false);
    CHECK(!a.resim && a.drains == 2);
    // both copies decided everything at the same frames
    CHECK(a.events == b.events);
    for (const auto& e : a.events) {
        std::printf("  %s %s\n", fight2_timer_found ? "found" : "stale", e.c_str());
    }
}

int main() {
    TestFinder();
    RunSequence(true);
    RunSequence(false);
    std::printf("fight2_sequence_test: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
