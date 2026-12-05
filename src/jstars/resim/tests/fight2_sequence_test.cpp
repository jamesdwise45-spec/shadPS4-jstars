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
// - the two copies confirm and drain at different times and still arm at the same frame or not at all: the arm
//   decision (ArmAgreement) is fed with confirmed frames only and names a netcore frame `lead` frames ahead
// - lobby fight 2: the owner hangs off the path's node Q (FightRoot candidate "path Q")
// - an owner switch (stale -> new) is not proof by itself; the new timer has to count
// - Explore (diagnostic) finds an owner two hops from the battle object

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "jstars/m0/fight_root.h"
#include "jstars/resim/fight_clock.h"

using namespace JStars;
namespace FR = M0::FightRoot;
using Resim::ArmAgreement;
using Resim::FightClock;
using Resim::FrameRecord;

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
    // lobby fight 2: scene object 0, path R = [Q+0x10] = 0, the owner off Q through the routes (gate 6de5bf7)
    {
        Mem q;
        const uint64_t p0 = 0x20f2f8950ull, q0 = 0x20f4fcdc0ull, t = 0x20f4fd430ull;
        q.Owner(t, 0x20f865ec0ull, 0x20f52d268ull);
        q.w[kEboot + FR::kPathBase] = p0;
        q.w[p0 + 0xf0] = q0;
        q.w[0x20f600000ull + 0x208] = t; // route 1 only: +0x100 -> +0x208
        q.w[q0 + 0x100] = 0x20f600000ull;
        CHECK(Find(q, &r) && r.owner == t && r.source == FR::Source::Q && r.step == 1);
        q.w[0x20f610000ull + 0x88] = t; // route 0 too: the first route wins
        q.w[q0 + 0xf8] = 0x20f610000ull;
        CHECK(Find(q, &r) && r.owner == t && r.source == FR::Source::Q && r.step == 0);
        // a stale object on a route (no vtables): skipped, the next route finds it
        q.w[0x20f610000ull + 0x88] = 0x20f700000ull;
        CHECK(Find(q, &r) && r.owner == t && r.step == 1);
        // the path itself wins when it is valid (fight 1)
        const uint64_t r0 = 0x20f800000ull, s0 = 0x20f810000ull, t1 = 0x20f4fd340ull;
        q.Owner(t1, 0x20f866000ull, 0x20f52d300ull);
        q.w[q0 + 0x10] = r0;
        q.w[r0 + 0x10] = s0;
        q.w[s0 + FR::kOwner] = t1;
        CHECK(Find(q, &r) && r.owner == t1 && r.source == FR::Source::Path);
        // nothing on any route: not found
        Mem e;
        e.w[kEboot + FR::kPathBase] = p0;
        e.w[p0 + 0xf0] = q0;
        CHECK(!Find(e, &r));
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

// One PC. The guest state stream is the same on both PCs for confirmed frames; what differs is local timing: how far
// behind its confirmed frame is while predicting (conf_lag) and how long a drain takes (drain_lag). The PC feeds the
// agreement only confirmed frames and arms only at ArmNow, in lockstep, as resim_link's PhaseStep.
struct Copy {
    ArmAgreement agree;
    const std::vector<FrameRecord>* stream = nullptr; // the confirmed record of every frame (index = frame)
    uint64_t conf_lag, drain_lag;
    enum { Lockstep, Resim, Draining } phase = Lockstep;
    uint64_t drain_until = 0, offs_mark = 0, missed = 0;
    std::vector<uint64_t> local_drains; // frames where this PC drains for a reason of its own (refused saves, mappings)
    bool drain_always = false;          // drains on its own at every boundary in resim (a persistent local cause)
    // per-PC re-join back-off, as resim_link (RejoinBackoff): 30, 60, 120, ... frames, capped at 600
    uint64_t rejoin_arms = ~uint64_t{0}, rejoin_step = 0, rejoin_not_before = 0, backoff_logs = 0;
    std::vector<uint64_t> waits;
    void Backoff(uint64_t f) {
        if (rejoin_arms != agree.arms) {
            rejoin_arms = agree.arms;
            rejoin_step = 0;
        }
        const uint64_t wait = std::min<uint64_t>(agree.every << std::min<uint64_t>(rejoin_step, 16), 600);
        ++rejoin_step;
        rejoin_not_before = f + wait;
        waits.push_back(wait);
        ++backoff_logs;
    }
    std::vector<uint64_t> configures;
    std::vector<std::string> events;

    Copy(uint64_t conf, uint64_t drain) : conf_lag(conf), drain_lag(drain) {}

    // The boundary before frame f runs: records 0..f-1 exist; as resim_link, frames up to f-2 are fed in lockstep
    // (the last run's record is taken after the boundary), and up to f-1-conf_lag while predicting or draining.
    void Boundary(uint64_t f) {
        const uint64_t lag = phase == Lockstep ? 2 : conf_lag + 1;
        if (f >= lag) {
            const uint64_t upto = f - lag;
            uint64_t g = agree.next == ArmAgreement::kNone ? upto : agree.next;
            for (; g <= upto; ++g) {
                agree.Feed((*stream)[g]);
                agree.note_no_clock = false;
            }
        }
        const bool local =
            drain_always || std::find(local_drains.begin(), local_drains.end(), f) != local_drains.end();
        if (phase == Resim && (agree.offs != offs_mark || local)) {
            phase = Draining;
            drain_until = f + drain_lag;
            events.push_back((local ? "local-drain@" : "drain@") + std::to_string(f));
        }
        if (phase == Draining && f >= drain_until) {
            phase = Lockstep;
            if (agree.armed) {
                Backoff(f);
            }
        }
        if (phase != Lockstep && agree.ArmNow(f)) {
            ++missed;
        }
        if (rejoin_arms != agree.arms) {
            rejoin_arms = agree.arms;
            rejoin_step = 0;
            rejoin_not_before = 0;
        }
        if (phase == Lockstep && (agree.ArmNow(f) || (agree.RejoinNow(f) && f >= rejoin_not_before))) {
            phase = Resim;
            offs_mark = agree.offs;
            configures.push_back(f);
            events.push_back("configure@" + std::to_string(f));
        }
    }
};

static uint64_t H(uint64_t x) {
    return (x * 0x9e3779b97f4a7c15ull) | 1;
}

struct Pair {
    Copy a, b;
    std::vector<FrameRecord> stream;
    Pair(uint64_t ca, uint64_t da, uint64_t cb, uint64_t db) : a(ca, da), b(cb, db) {
        a.stream = &stream;
        b.stream = &stream;
    }
    Pair(const Pair&) = delete;
    void Frame(uint64_t timer, uint64_t motion, uint64_t scene, uint64_t owner) {
        const uint64_t f = stream.size();
        a.Boundary(f);
        b.Boundary(f);
        FrameRecord r;
        r.frame = f;
        r.timer = timer;
        r.motion = motion;
        r.scene = scene;
        r.owner = owner;
        stream.push_back(r); // what frame f left, confirmed later
    }
};

// fight2: 0 = the owner is found in fight 2, 1 = no owner found, 2 = a stale owner (fight 1's) whose timer is frozen
static void RunSequence(int fight2) {
    // host: confirms 2 frames behind, drains fast; join: 9 behind, drains slowly
    Pair p(2, 3, 9, 25);
    Copy &a = p.a, &b = p.b;
    const uint64_t kBattle = 0x5'007d0000ull, kCharsel = 0x5'007be340ull, kLoader = 0x0'007da4f0ull;
    const uint64_t t1 = 0x20f4fd340ull, t2 = 0x20f4fd430ull;
    const char* tag = fight2 == 0 ? "found" : fight2 == 1 ? "none" : "stale";
    for (int i = 0; i < 300; ++i) p.Frame(0, 0, kCharsel, 0);
    for (int i = 0; i < 300; ++i) p.Frame(0, 0, kLoader, 0);
    // fight 1 intro: the timer exists, does not count
    for (int i = 0; i < 400; ++i) p.Frame(H(1000), H(i), kBattle, t1);
    CHECK(a.configures.empty() && b.configures.empty());
    // fight 1
    for (int i = 0; i < 3000; ++i) p.Frame(H(2000 + i), H(5000 + i), kBattle, t1);
    CHECK(a.configures.size() == 1 && a.phase == Copy::Resim && b.configures.size() == 1 && b.phase == Copy::Resim);
    // fight end: the clock stops, the fighters pose
    const uint64_t frozen = H(4999);
    for (int i = 0; i < 600; ++i) p.Frame(frozen, H(9000 + i), kBattle, t1);
    CHECK(a.phase == Copy::Lockstep && b.phase == Copy::Lockstep && a.agree.offs == 1);
    // results / pause -> Re-select -> character select, loading
    for (int i = 0; i < 600; ++i) p.Frame(frozen, 0, kCharsel, fight2 == 2 ? t1 : 0);
    for (int i = 0; i < 300; ++i) p.Frame(frozen, 0, kLoader, fight2 == 2 ? t1 : 0);
    const uint64_t owner2 = fight2 == 0 ? t2 : fight2 == 2 ? t1 : 0;
    // fight 2 intro: the fighters move
    for (int i = 0; i < 400; ++i) p.Frame(fight2 == 0 ? H(7000) : frozen, H(20000 + i), kBattle, owner2);
    CHECK(a.configures.size() == 1 && b.configures.size() == 1); // the intro never arms
    for (int i = 0; i < 3000; ++i) p.Frame(fight2 == 0 ? H(30000 + i) : frozen, H(40000 + i), kBattle, owner2);
    if (fight2 == 0) {
        CHECK(a.configures.size() == 2 && b.configures.size() == 2);
    } else {
        CHECK(a.configures.size() == 1 && b.configures.size() == 1 && a.phase == Copy::Lockstep);
        CHECK(a.agree.clock.FightWithoutClock(4));
    }
    for (int i = 0; i < 300; ++i) p.Frame(fight2 == 0 ? H(32999) : frozen, 0, kCharsel, 0);
    CHECK(a.phase == Copy::Lockstep && b.phase == Copy::Lockstep);
    CHECK(a.configures == b.configures); // the same frames, although they confirm and drain at different times
    CHECK(a.missed == 0 && b.missed == 0);
    for (const auto& e : a.events) {
        std::printf("  %s host %s\n", tag, e.c_str());
    }
    for (const auto& e : b.events) {
        std::printf("  %s join %s\n", tag, e.c_str());
    }
}

// Randomised: the same guest-state stream, random confirmation lags (1..10) and drain lags (0..40) per PC. Each pair
// arms at the same frames or not at all, and never misses an agreed frame.
static void TestPeersArmAlike() {
    uint64_t seed = 0x1234567ull;
    auto rnd = [&]() {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        return seed;
    };
    int armed_runs = 0;
    for (int run = 0; run < 200; ++run) {
        Pair p(1 + rnd() % 10, rnd() % 41, 1 + rnd() % 10, rnd() % 41);
        uint64_t timer = 0, owner = 0, scene = 1;
        for (int seg = 0; seg < 12; ++seg) {
            // menu, intro, counting fight, pause, or a fight whose owner is not found
            const int kind = int(rnd() % 5);
            const int len = 50 + int(rnd() % 400);
            bool battle = true;
            if (kind == 0) {
                scene = 1 + rnd() % 3, battle = false, owner = 0;
            } else if (kind == 4) {
                scene = 9, owner = 0;
            } else {
                scene = 9, owner = 0x20f000000ull + (rnd() % 3) * 0x1000;
            }
            for (int i = 0; i < len; ++i) {
                if (kind == 2 || kind == 4) {
                    ++timer;
                }
                p.Frame(battle ? H(timer + 1) : 0, battle ? H(p.stream.size() + 7) : 0, scene, owner);
            }
        }
        CHECK(p.a.configures == p.b.configures);
        CHECK(p.a.missed == 0 && p.b.missed == 0);
        armed_runs += p.a.configures.empty() ? 0 : 1;
    }
    CHECK(armed_runs > 50); // the random runs do arm
}

// B1 (review of 55727e8): one PC drains for a reason of its own while the agreement stays armed (a mid-fight asset
// load maps memory on that PC only). It re-joins at the next try frame instead of playing the round in lockstep.
static void TestLocalDrainRejoins() {
    Pair p(2, 3, 9, 25);
    const uint64_t kBattle = 0x5'007d0000ull, t = 0x20f4fd430ull;
    p.b.local_drains = {2000, 2500};
    for (int i = 0; i < 300; ++i) p.Frame(0, 0, 1, 0);
    for (int i = 0; i < 300; ++i) p.Frame(H(1000), H(i), kBattle, t); // intro
    for (int i = 0; i < 3000; ++i) p.Frame(H(2000 + i), H(5000 + i), kBattle, t);
    CHECK(p.a.configures.size() == 1);
    CHECK(p.b.configures.size() == 3 && p.b.configures[0] == p.a.configures[0]);
    for (size_t i = 1; i < p.b.configures.size(); ++i) {
        CHECK(p.b.configures[i] % 30 == 0);
        CHECK(p.b.configures[i] > p.b.local_drains[i - 1] + p.b.drain_lag);
        // back-off within one agreement: 30 frames, then 60; then the next try frame
        const uint64_t wait = uint64_t(30) << (i - 1);
        CHECK(p.b.configures[i] >= p.b.local_drains[i - 1] + p.b.drain_lag + wait);
        CHECK(p.b.configures[i] <= p.b.local_drains[i - 1] + p.b.drain_lag + wait + 30);
    }
    CHECK(p.a.phase == Copy::Resim && p.b.phase == Copy::Resim);
    // the agreed off still ends both
    for (int i = 0; i < 300; ++i) p.Frame(H(4999), H(9000 + i), kBattle, t);
    CHECK(p.a.phase == Copy::Lockstep && p.b.phase == Copy::Lockstep);
    CHECK(p.a.missed == 0 && p.b.missed == 0);
    for (const auto& e : p.b.events) {
        std::printf("  local-drain join %s\n", e.c_str());
    }
}

// A PC still draining at the agreed frame (drain longer than the lead) re-joins at the next try frame.
static void TestMissedArmRejoins() {
    Pair p(2, 3, 9, 200);
    const uint64_t kBattle = 0x5'007d0000ull, t1 = 0x20f4fd340ull, t2 = 0x20f4fd430ull;
    for (int i = 0; i < 300; ++i) p.Frame(H(1000), H(i), kBattle, t1);
    for (int i = 0; i < 1000; ++i) p.Frame(H(2000 + i), H(5000 + i), kBattle, t1); // fight 1, armed
    p.Frame(H(2999), H(1), 2, 0);                                                    // straight into fight 2's scene
    for (int i = 0; i < 1000; ++i) p.Frame(H(9000 + i), H(7000 + i), kBattle, t2);
    CHECK(p.a.configures.size() == 2 && p.b.configures.size() == 2);
    CHECK(p.b.missed == 1); // the missed-arm path ran
    CHECK(p.b.configures[1] > p.a.configures[1] && p.b.configures[1] % 30 == 0);
}

// S2 (review of c6ef831): a PC with a persistent local cause (it drains at once every time it re-joins) backs off
// 30, 60, 120, ... frames, capped at 600; its re-joins and back-off log lines stay bounded; the other PC is untouched.
static void TestRejoinLoopBacksOff() {
    Pair p(2, 3, 9, 5);
    const uint64_t kBattle = 0x5'007d0000ull, t = 0x20f4fd430ull;
    for (int i = 0; i < 300; ++i) p.Frame(H(1000), H(i), kBattle, t);
    p.b.drain_always = true;
    for (int i = 0; i < 9000; ++i) p.Frame(H(2000 + i), H(5000 + i), kBattle, t); // a 5-minute round
    CHECK(p.a.configures.size() == 1 && p.a.phase == Copy::Resim);
    CHECK(!p.b.waits.empty());
    for (size_t i = 1; i < p.b.waits.size(); ++i) {
        CHECK(p.b.waits[i] >= p.b.waits[i - 1] && p.b.waits[i] <= 600);
    }
    CHECK(p.b.waits.back() == 600);
    // 30+60+120+240+480 = 930 frames, then one try per ~600: about 5 + 8100/600 < 25 re-joins in 9000 frames
    CHECK(p.b.configures.size() < 25 && p.b.backoff_logs < 25);
    std::printf("  rejoin loop: %zu re-joins, %llu back-off lines, last wait %llu frames\n", p.b.configures.size(),
                (unsigned long long)p.b.backoff_logs, (unsigned long long)p.b.waits.back());
}

// Owner gone for one confirmed frame (a racy read during a load): held, no agreed off; two frames: off.
static void TestOwnerGoneDebounce() {
    ArmAgreement g;
    uint64_t f = 0;
    auto feed = [&](uint64_t timer, uint64_t owner) {
        FrameRecord r;
        r.frame = f++;
        r.timer = timer;
        r.motion = H(f);
        r.scene = 9;
        r.owner = owner;
        g.Feed(r);
    };
    for (int i = 0; i < 200; ++i) feed(H(i + 1), 0x1000);
    CHECK(g.armed && g.offs == 0);
    feed(0, 0); // one frame without the owner
    for (int i = 0; i < 10; ++i) feed(H(300 + i), 0x1000);
    CHECK(g.armed && g.offs == 0);
    feed(0, 0);
    feed(0, 0); // two in a row
    CHECK(!g.armed && g.offs == 1);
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
    TestLocalDrainRejoins();
    TestMissedArmRejoins();
    TestRejoinLoopBacksOff();
    TestOwnerGoneDebounce();
    TestOwnerSwitch();
    TestExplore();
    std::printf("fight2_sequence_test: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
