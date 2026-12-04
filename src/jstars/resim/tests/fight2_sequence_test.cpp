// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// fight2_sequence_test.cpp -- host test of the two-fight sequence (fight 1 -> results -> character select ->
// fight 2) for the fight-clock owner finder (jstars/m0/fight_root.h) and the fight clock (jstars/resim/fight_clock.h).
//
// Run 20261204-165922: after fight 1 the documented timer path stayed stale, the timer never moved again, so the
// lockstep -> resim gate never opened in fight 2 (one configuration only). Run 20261204-1816 (fight 2 by Pause ->
// Re-select): no owner was found in fight 2, the fighters' motion armed resim at different frames on the two PCs
// (host 9643 / 9751, join 9641 / 9741). Checked here on fake guest memory:
// - fight 1: the path and the scene candidates find the same owner; the clock is the timer; running, configure 1
// - fight end: the timer stops -> drain; results: no configure while the fighters pose
// - character select: scene change, no fighters -> not running
// - fight 2 with the owner found: the new owner is found (the stale path is not used); configure 2
// - fight 2 with no owner found (or a stale owner whose timer never counts): no configure at all; the fight stays in
//   lockstep on both copies (the fighters' motion never arms)
// - the two copies drain at different frames (this PC's confirmation timing) and still arm at the same frame or not
//   at all: the gate reads guest state only and is tried at multiples of 30 frames
// - an owner switch (stale -> new) is not proof by itself; the new timer has to count
// - Explore (diagnostic) finds an owner two hops from the battle object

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
    uint64_t lockstep_at = 0; // draining until this frame (this PC's confirmation timing)
    uint64_t drain_lag = 0;
    uint64_t mark = 0;
    std::vector<std::string> events;

    explicit Copy(uint64_t lag) : drain_lag(lag) {}

    // One frame, as resim_link's PhaseStep: lockstep tries at multiples of 30 frames (FightClock::TryAt) when the
    // clock runs and the fight-clock require entry holds (Rewind::ResolveRegion: the owner is found, elapsed != 0,
    // the timer proven); resim drains on a stopped clock (60), a scene change or the fight state gone, checked every
    // 30 frames; draining ends after this copy's own lag.
    void Frame(uint64_t f, uint64_t timer, uint32_t elapsed, uint64_t motion, uint64_t scene, bool battle,
               uint64_t owner) {
        clock.Update(owner != 0 ? timer : 0, motion, scene, owner);
        if (!resim && f < lockstep_at) {
            return; // draining
        }
        if (!resim) {
            if (!FightClock::TryAt(f, 30)) {
                return;
            }
            const bool require = battle && owner != 0 && elapsed != 0 && clock.timer_proven;
            if (clock.Running(4) && require) {
                resim = true;
                ++configs;
                mark = clock.scene_changes;
                events.push_back("configure@" + std::to_string(f) + (clock.UsesTimer() ? ":timer" : ":other"));
            }
        } else if (f % 30 == 0 && (clock.Stopped(60) || clock.SceneChangedSince(mark) || !battle || owner == 0)) {
            resim = false;
            ++drains;
            lockstep_at = f + drain_lag;
            events.push_back("drain@" + std::to_string(f));
        }
    }
};

static uint64_t H(uint64_t x) {
    return (x * 0x9e3779b97f4a7c15ull) | 1;
}

static std::vector<std::string> Configures(const Copy& c) {
    std::vector<std::string> out;
    for (const auto& e : c.events) {
        if (e.rfind("configure@", 0) == 0) {
            out.push_back(e);
        }
    }
    return out;
}

// fight2: 0 = the owner is found in fight 2, 1 = no owner found, 2 = a stale owner (fight 1's) whose timer is frozen
static void RunSequence(int fight2) {
    // host drains fast, join slow (different confirmation timing): the arm frames must still agree
    Copy a(3), b(17);
    const uint64_t kBattle = 0x5'007d0000ull, kCharsel = 0x5'007be340ull, kLoader = 0x0'007da4f0ull;
    const uint64_t t1 = 0x20f4fd340ull, t2 = 0x20f600000ull;
    const char* tag = fight2 == 0 ? "found" : fight2 == 1 ? "none" : "stale";
    uint64_t f = 0;
    auto both = [&](uint64_t timer, uint32_t elapsed, uint64_t motion, uint64_t scene, bool battle, uint64_t owner) {
        ++f;
        a.Frame(f, timer, elapsed, motion, scene, battle, owner);
        b.Frame(f, timer, elapsed, motion, scene, battle, owner);
    };
    // character select, loading
    for (int i = 0; i < 300; ++i) both(0, 0, 0, kCharsel, false, 0);
    for (int i = 0; i < 300; ++i) both(0, 0, 0, kLoader, false, 0);
    // fight 1 intro: battle scene, fighters animate, the timer exists but does not count yet
    for (int i = 0; i < 400; ++i) both(H(1000), 0, H(i), kBattle, true, t1);
    CHECK(a.configs == 0);
    // fight 1: the timer counts
    for (int i = 0; i < 3000; ++i) both(H(2000 + i), uint32_t(i + 1), H(5000 + i), kBattle, true, t1);
    CHECK(a.configs == 1 && a.resim && b.configs == 1 && b.resim);
    CHECK(!a.events.empty() && a.events[0].find(":timer") != std::string::npos);
    // fight end: the clock stops, the fighters pose on the results screen
    const uint64_t frozen = H(4999);
    for (int i = 0; i < 600; ++i) both(frozen, 3000, H(9000 + i), kBattle, true, t1);
    CHECK(!a.resim && a.drains == 1 && !b.resim && b.drains == 1);
    CHECK(a.configs == 1); // no configuration while the fighters pose: the proven timer stands still
    // results -> character select (pause -> Re-select goes the same way), loading; the owner is gone
    for (int i = 0; i < 600; ++i) both(frozen, 3000, 0, kCharsel, false, fight2 == 2 ? t1 : 0);
    for (int i = 0; i < 300; ++i) both(frozen, 3000, 0, kLoader, false, fight2 == 2 ? t1 : 0);
    CHECK(a.configs == 1 && b.configs == 1);
    const uint64_t owner2 = fight2 == 0 ? t2 : fight2 == 2 ? t1 : 0;
    // fight 2 intro: the fighters move (the motion that armed resim in run 20261204-1816)
    for (int i = 0; i < 400; ++i) {
        both(fight2 == 0 ? H(7000) : frozen, fight2 == 0 ? 0 : 3000, H(20000 + i), kBattle, true, owner2);
    }
    CHECK(a.configs == 1 && b.configs == 1); // the intro never arms
    // fight 2
    for (int i = 0; i < 3000; ++i) {
        both(fight2 == 0 ? H(30000 + i) : frozen, fight2 == 0 ? uint32_t(i + 1) : 3000, H(40000 + i), kBattle, true,
             owner2);
    }
    if (fight2 == 0) {
        CHECK(a.configs == 2 && a.resim && b.configs == 2 && b.resim); // fight 2 re-found: two configurations
        CHECK(a.clock.UsesTimer());
    } else {
        // no owner, or one that never counts: this fight stays in lockstep on both copies
        CHECK(a.configs == 1 && !a.resim && b.configs == 1 && !b.resim);
        CHECK(!a.clock.UsesTimer() && a.clock.FightWithoutClock(4));
    }
    // fight 2 ends, back to character select
    for (int i = 0; i < 300; ++i) {
        both(fight2 == 0 ? H(32999) : frozen, 3000, 0, kCharsel, false, fight2 == 2 ? t1 : 0);
    }
    CHECK(!a.resim && !b.resim);
    CHECK(a.drains == b.drains);
    // both copies armed at the same frames (or not at all), although they drained with different lags
    CHECK(Configures(a) == Configures(b));
    for (const auto& e : a.events) {
        std::printf("  %s %s\n", tag, e.c_str());
    }
}

// Two peers, randomised: the same guest-state stream, different drain lags (0..29 frames). Each pair must arm at the
// same frames or not at all.
static void TestPeersArmAlike() {
    uint64_t seed = 0x1234567ull;
    auto rnd = [&]() {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        return seed;
    };
    for (int run = 0; run < 200; ++run) {
        Copy a(rnd() % 30), b(rnd() % 30);
        uint64_t f = 0, timer = 0;
        uint32_t elapsed = 0;
        uint64_t owner = 0, scene = 1;
        bool battle = false;
        for (int seg = 0; seg < 12; ++seg) {
            // a random stretch: menu, intro, counting fight, pause, or a fight whose owner is not found
            const int kind = int(rnd() % 5);
            const int len = 100 + int(rnd() % 400);
            if (kind == 0) {
                scene = 1 + rnd() % 3, battle = false, owner = 0, elapsed = 0;
            } else if (kind == 4) {
                scene = 9, battle = true, owner = 0;
            } else {
                scene = 9, battle = true, owner = 0x20f000000ull + (rnd() % 3) * 0x1000;
            }
            for (int i = 0; i < len; ++i) {
                ++f;
                if (kind == 2 || kind == 4) {
                    ++elapsed, ++timer;
                }
                const uint64_t motion = battle ? H(f) : 0;
                a.Frame(f, H(timer), elapsed, motion, scene, battle, owner);
                b.Frame(f, H(timer), elapsed, motion, scene, battle, owner);
            }
        }
        CHECK(Configures(a) == Configures(b));
        for (const auto& e : Configures(a)) {
            CHECK(e.find(":timer") != std::string::npos);
        }
    }
}

static void TestOwnerSwitch() {
    FightClock c;
    // stale owner t1 with a frozen timer, then t2 with another value: the switch is no proof
    for (int i = 0; i < 10; ++i) c.Update(H(1), H(i), 5, 0x1000);
    CHECK(!c.timer_proven);
    c.Update(H(2), H(100), 5, 0x2000);
    CHECK(!c.timer_proven && c.owner_changes == 1 && c.Stopped(4));
    c.Update(H(3), H(101), 5, 0x2000); // t2's timer counts
    CHECK(c.timer_proven && c.Running(4));
    // the owner goes away: no proof, no motion stand-in
    c.Update(0, H(102), 5, 0);
    CHECK(!c.timer_proven && c.Stopped(4) && c.FightWithoutClock(4));
    CHECK(FightClock::TryAt(9630, 30) && !FightClock::TryAt(9643, 30) && !FightClock::TryAt(9641, 30));
}

static void TestExplore() {
    Mem m;
    const uint64_t battle = 0x20f530850ull, mid = 0x20f540000ull, t = 0x20f4fd340ull;
    m.w[kEboot + FR::kBattle] = battle;
    m.w[battle + 0x48] = mid;
    m.w[mid + 0x20] = t;
    m.Owner(t, 0x20f865ec0ull, 0x20f52d268ull);
    FR::Result r;
    CHECK(!Find(m, &r)); // not a Find candidate
    FR::Hit hits[4];
    const int n = FR::Explore([&m](uint64_t a, uint64_t* v) { return m.Read(a, v); }, kEboot, hits, 4);
    CHECK(n == 1 && hits[0].root == 1 && hits[0].off1 == 0x48 && hits[0].off2 == 0x20 && hits[0].owner == t);
    // directly in the battle object
    m.w[battle + 0x10] = t;
    const int n2 = FR::Explore([&m](uint64_t a, uint64_t* v) { return m.Read(a, v); }, kEboot, hits, 4);
    CHECK(n2 == 2 && hits[0].off1 == 0x10 && hits[0].off2 == -1);
    // nothing plausible: nothing found, no fault
    Mem e;
    e.w[kEboot + FR::kBattle] = 0x10000000123ull;
    CHECK(FR::Explore([&e](uint64_t a, uint64_t* v) { return e.Read(a, v); }, kEboot, hits, 4) == 0);
}

int main() {
    TestFinder();
    RunSequence(0);
    RunSequence(1);
    RunSequence(2);
    TestPeersArmAlike();
    TestOwnerSwitch();
    TestExplore();
    std::printf("fight2_sequence_test: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
