// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// no_pause_test.cpp -- no pause menu in online fights (no_pause.h): the fight facts read through fake guest memory, the
// fight gate over a whole session (menus, intro, fight, KO, post-fight menu, re-select, fight 2, restart), the setting
// (offline / netplay without the profile / tester profile / an explicit 0 winning), the handshake's config text (two
// PCs that disagree are refused with "Match settings differ"), and two host loops over a simulated network where each
// PC masks its own pad from its own (differently timed) view of the fight: both PCs run the same, masked inputs.

#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "jstars/net/handshake.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/net/no_pause.h"
#include "jstars/net/tests/pair.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
namespace FR = JStars::M0::FightRoot;

namespace {

constexpr uint16_t kOpt = NoPause::kOptions;

// ---- fake guest memory: the documented fight clock path to a valid owner T
struct Mem {
    std::map<uint64_t, uint64_t> m;
    uint64_t eboot = 0x8'0000'0000ull;
    auto Fn() const {
        return [this](uint64_t a, uint64_t* v) {
            const auto it = m.find(a);
            *v = it == m.end() ? 0 : it->second;
            return it != m.end();
        };
    }
    // T at `t` reachable through the path, its timer at `tm` with elapsed frames `elapsed`
    void Fight(uint64_t t, uint64_t tm, uint32_t elapsed) {
        const uint64_t p = 0x2'0000'1000, q = 0x2'0000'2000, r = 0x2'0000'3000, s = 0x2'0000'4000, rng = t + 0x900;
        m[eboot + FR::kPathBase] = p;
        m[p + 0xf0] = q;
        m[q + 0x10] = r;
        m[r + 0x10] = s;
        m[s + FR::kOwner] = t;
        m[t + FR::kTimer] = tm;
        m[tm] = eboot + FR::kTimerVt;
        m[t + FR::kRng] = rng;
        m[rng] = eboot + FR::kRngVt;
        m[tm + NoPause::kTimerElapsed] = 0xABCD'0000'0000ull | elapsed; // the next u32 must not leak in
    }
    void Scene(uint32_t id, uint64_t vt_off) {
        const uint64_t mgr = 0x2'0000'8000, obj = 0x2'0000'9000;
        m[eboot + FR::kSceneManager] = mgr;
        m[mgr + FR::kSceneId] = id;
        m[mgr + FR::kSceneObject] = obj;
        m[obj] = eboot + vt_off;
    }
};

void TestReadSample() {
    Mem g;
    NoPause::Sample s = NoPause::ReadSample(g.Fn(), g.eboot);
    CHECK(s.owner == 0 && !s.timer && s.scene == 0, "empty memory: no owner, no scene");
    g.Scene(5, 0x7be340); // character select
    s = NoPause::ReadSample(g.Fn(), g.eboot);
    CHECK(s.owner == 0 && s.scene == ((uint64_t{5} << 32) | 0x7be340), "charsel: scene key %llx, no owner",
          (unsigned long long)s.scene);
    g.Fight(0x2'0f4f'd340, 0x2'0f50'0000, 317);
    s = NoPause::ReadSample(g.Fn(), g.eboot);
    CHECK(s.owner == 0x2'0f4f'd340 && s.timer && s.elapsed == 317, "fight: owner via the path, elapsed %u", s.elapsed);
    // a stale owner whose timer object lost its vtable is not a fight
    g.m[0x2'0f50'0000] = 0x1234;
    s = NoPause::ReadSample(g.Fn(), g.eboot);
    CHECK(s.owner == 0 && !s.timer, "stale owner (freed timer): no fight");
    // full = false (the boundary's sample): outside the battle scene the owner is not searched, the scene key is the same
    g.m[0x2'0f50'0000] = 0; // undo the stale vtable above
    g.Fight(0x2'0f4f'd340, 0x2'0f50'0000, 318);
    s = NoPause::ReadSample(g.Fn(), g.eboot, false);
    CHECK(s.owner == 0 && !s.timer && s.scene == ((uint64_t{5} << 32) | 0x7be340),
          "non-battle scene, full=false: scene key %llx, no owner search", (unsigned long long)s.scene);
    Mem b;
    b.Fight(0x2'0f4f'd340, 0x2'0f50'0000, 319);
    s = NoPause::ReadSample(b.Fn(), b.eboot, false);
    const NoPause::Sample f = NoPause::ReadSample(b.Fn(), b.eboot, true);
    CHECK(s.scene == 0 && s.owner == f.owner && s.timer == f.timer && s.elapsed == f.elapsed && s.owner != 0,
          "battle scene (key 0), full=false: the same owner and timer as full=true (elapsed %u)", s.elapsed);
}

// One session from the gate's point of view (one sample per first-run boundary).
constexpr uint64_t kCharsel = (uint64_t{5} << 32) | 0x7be340, kStage = (uint64_t{8} << 32) | 0x7c62d0,
                   kLoader = (uint64_t{10} << 32) | 0x7cad40, kBattle = 0;
struct Timeline {
    NoPause::Gate gate;
    void Step(NoPause::Sample s) {
        gate.Update(s);
    }
    // n frames in `scene`; owner 0 = not found; the timer counts from frame `count_from` (-1: still)
    void Run(int n, uint64_t scene, uint64_t owner, int count_from, uint32_t* elapsed) {
        for (int i = 0; i < n; ++i) {
            if (owner != 0 && count_from >= 0 && i >= count_from)
                ++*elapsed;
            Step(NoPause::Sample{owner, owner != 0, owner != 0 ? *elapsed : 0, scene});
        }
    }
};

void TestGateSession() {
    Timeline t;
    uint32_t el = 0;
    // boot: no scene yet (key 0 before any scene is not a battle)
    t.Run(100, kBattle, 0, -1, &el);
    CHECK(!t.gate.InFight() && t.gate.Mask(kOpt) == kOpt, "boot: OPTIONS untouched");
    // character select and stage select use OPTIONS ("Finish", slot popup): untouched
    t.Run(200, kCharsel, 0, -1, &el);
    CHECK(!t.gate.InFight() && t.gate.Mask(0xFFFF) == 0xFFFF && !t.gate.NoteBlocked(kOpt), "charsel: untouched");
    t.Run(50, kStage, 0, -1, &el);
    CHECK(!t.gate.InFight() && t.gate.Mask(kOpt) == kOpt, "stage select: untouched");
    // a stale owner seen from a menu scene does not mask
    t.Run(20, kStage, 0x2'0f4f'd340, -1, &el);
    CHECK(!t.gate.InFight(), "stage select with a stale owner: untouched");
    t.Run(100, kLoader, 0, -1, &el);
    CHECK(!t.gate.InFight(), "battle loader: untouched");
    // fight 1: battle scene, owner found (intro: timer still)
    t.Run(100, kBattle, 0x2'0f4f'd340, -1, &el);
    CHECK(t.gate.InFight() && t.gate.Mask(kOpt | 0x4000) == 0x4000, "intro: OPTIONS masked, other buttons kept");
    t.Run(600, kBattle, 0x2'0f4f'd340, 0, &el);
    CHECK(t.gate.InFight() && t.gate.Mask(kOpt) == 0, "fight: OPTIONS masked");
    CHECK(!t.gate.NoteBlocked(0x4000), "no OPTIONS held: no log");
    CHECK(t.gate.NoteBlocked(kOpt), "first blocked press of the fight: logged");
    CHECK(!t.gate.NoteBlocked(kOpt), "second press of the same fight: not logged again");
    // a long cut-in shorter than kEndStill: still the fight
    t.Run(int(NoPause::kEndStill) - 1, kBattle, 0x2'0f4f'd340, -1, &el);
    t.Run(10, kBattle, 0x2'0f4f'd340, 0, &el);
    CHECK(t.gate.InFight() && !t.gate.Ended(), "timer still < kEndStill, then counting: still the fight");
    // one unresolvable frame mid-fight keeps the mask
    t.Step(NoPause::Sample{0, false, 0, kBattle});
    CHECK(t.gate.InFight(), "one unresolvable frame mid-fight: masked");
    t.Run(5, kBattle, 0x2'0f4f'd340, 0, &el);
    CHECK(t.gate.InFight() && !t.gate.NoteBlocked(kOpt), "same fight after the gap: masked, no second log");
    // KO: the proven timer stops -> the post-fight menu (same scene) gets OPTIONS back
    t.Run(int(NoPause::kEndStill) + 5, kBattle, 0x2'0f4f'd340, -1, &el);
    CHECK(!t.gate.InFight() && t.gate.Ended() && t.gate.Mask(kOpt) == kOpt, "post-fight menu: OPTIONS untouched");
    // the owner briefly missing on the post-fight menu: still ended
    t.Step(NoPause::Sample{0, false, 0, kBattle});
    t.Run(20, kBattle, 0x2'0f4f'd340, -1, &el);
    CHECK(!t.gate.InFight(), "post-fight menu after a gap: untouched");
    // Restart in the same scene: the timer starts over -> masked, logged again
    el = 0;
    t.Run(5, kBattle, 0x2'0f4f'd340, 0, &el);
    CHECK(t.gate.InFight() && t.gate.NoteBlocked(kOpt), "restart: masked, logged");
    // Re-select: loader, character select 2 (untouched)
    t.Run(10, (uint64_t{6} << 32) | 0x7da4f0, 0, -1, &el);
    t.Run(300, kCharsel, 0, -1, &el);
    CHECK(!t.gate.InFight() && t.gate.Mask(kOpt) == kOpt, "character select 2: untouched");
    t.Run(100, kLoader, 0, -1, &el);
    // fight 2 in a lobby match: the owner is NOT found -> the battle still masks, with a new log line
    t.Run(60, kBattle, 0, -1, &el);
    CHECK(t.gate.InFight() && t.gate.Mask(kOpt) == 0, "fight 2 without an owner: masked");
    CHECK(t.gate.NoteBlocked(kOpt), "fight 2: logged once more");
    t.Run(5000, kBattle, 0, -1, &el);
    CHECK(t.gate.InFight(), "fight 2 without an owner, 5000 frames: still masked (unknown inside a battle masks)");
    // fight 2 with a stale owner whose timer never moves: masked (never proven, never ended)
    t.Run(500, kBattle, 0x2'0f4f'd340, -1, &el);
    CHECK(t.gate.InFight(), "fight 2 with a stale (still) owner: masked");
    // leaving the battle (main menu): untouched again
    t.Run(10, (uint64_t{3} << 32) | 0x7c1490, 0, -1, &el);
    CHECK(!t.gate.InFight() && t.gate.Mask(kOpt) == kOpt, "main menu: untouched");
}

void TestSetting() {
    CHECK(!NoPause::SettingOn(nullptr) && !NoPause::SettingOn("") && !NoPause::SettingOn("0"), "off: unset, empty, 0");
    CHECK(NoPause::SettingOn("1") && NoPause::SettingOn("yes"), "on: 1");
    CHECK(std::string(NoPause::kEnvVar) == "JSTARS_NETPLAY_NO_PAUSE", "variable name");

    std::map<std::string, std::string> env;
    const auto get = [&env](const char* n) -> const char* {
        const auto it = env.find(n);
        return it == env.end() ? nullptr : it->second.c_str();
    };
    const auto find = [](const Profile::EnvList& l, const char* k) -> std::string {
        for (const auto& [a, b] : l)
            if (a == k)
                return b;
        return "<unset>";
    };
    CHECK(find(Profile::Defaults(get), NoPause::kEnvVar) == "<unset>", "offline: not set (nothing masked offline)");
    env["JSTARS_NETPLAY"] = "host";
    CHECK(find(Profile::Defaults(get), NoPause::kEnvVar) == "<unset>", "netplay without the profile: not set");
    env["JSTARS_NETPLAY_PROFILE"] = "tester";
    CHECK(find(Profile::Defaults(get), NoPause::kEnvVar) == "1", "tester profile: on by default");
    env["JSTARS_NETPLAY"] = "join:lobby";
    CHECK(find(Profile::Defaults(get), NoPause::kEnvVar) == "1", "lobby join: on by default");
    env[NoPause::kEnvVar] = "0";
    CHECK(find(Profile::Defaults(get), NoPause::kEnvVar) == "<unset>", "an explicit 0 wins over the profile");
    // the launcher copies TesterEnv() over its own environment: the setting must not be in it, so a 0 in the
    // launcher's environment reaches the game (launcher_app.cpp StartGame, lobby starts included)
    CHECK(find(Profile::TesterEnv(), NoPause::kEnvVar) == "<unset>", "not in the launcher's TesterEnv()");
}

void TestConfigText() {
    std::map<std::string, std::string> env{{"JSTARS_NETPLAY", "host"}, {"JSTARS_NETPLAY_PROFILE", "tester"}};
    const auto get = [&env](const char* n) -> const char* {
        const auto it = env.find(n);
        return it == env.end() ? nullptr : it->second.c_str();
    };
    for (const auto& [k, v] : Profile::Defaults(get))
        env[k] = v;
    const std::string on = Profile::ConfigText(get, "base", "tb1-1a2b3c4", "builtin-v102-00000000");
    CHECK(on.find("no_pause=1") != std::string::npos, "tester config text has no_pause=1");
    CHECK(on.size() <= kMaxConfigText, "fits the Hello field (%zu)", on.size());
    env[NoPause::kEnvVar] = "0";
    const std::string off = Profile::ConfigText(get, "base", "tb1-1a2b3c4", "builtin-v102-00000000");
    CHECK(off.find("no_pause") == std::string::npos, "=0: no word (texts of sessions without it unchanged)");
    CHECK(Profile::Fnv64(on) != Profile::Fnv64(off), "the setting changes the digest");
    // both PCs with =0 (tests): they agree
    CHECK(Profile::ConfigText(get, "base", "tb1-1a2b3c4", "builtin-v102-00000000") == off, "same env: same text");
    // a PC with the block against one without: the existing refusal
    HandshakeInfo a, b;
    a.config_text = on;
    b.config_text = off;
    a.config_digest = Profile::Fnv64(on);
    b.config_digest = Profile::Fnv64(off);
    const std::string why = RefusalText(Refusal::Config, a, b);
    CHECK(why.rfind("Match settings differ", 0) == 0, "mismatch: %s", why.c_str());
}

// Two PCs over a simulated network, delay-based host loops (pair.h). Each PC masks its own pad with its own gate,
// fed from its own view of the fight (PC 2 sees every change `lag` frames later, as a PC behind would): the inputs
// both PCs run must still be identical, and OPTIONS must never reach a fight on either side.
void TestPair() {
    // fight timeline by local frame: character select < 300, fight 1 intro 300-399, fight 400-1399, KO +
    // post-fight menu 1400-1799, character select 1800-2199, fight 2 (no owner found) 2200+
    // fight 2 has no found owner (lobby matches); character select uses OPTIONS
    const auto sample = [](int f) {
        NoPause::Sample s;
        const bool f1 = f >= 300 && f < 1800, f2 = f >= 2200;
        if (!f1 && !f2) {
            s.scene = kCharsel;
            return s;
        }
        s.scene = kBattle;
        if (f2)
            return s; // owner not found
        s.owner = 0x2'0f4f'd340;
        s.timer = true;
        s.elapsed = uint32_t(f < 400 ? 0 : f < 1400 ? f - 400 : 1000);
        return s;
    };
    struct Pc {
        NoPause::Gate gate;
        int lag = 0;
        std::vector<int> masked_at; // the local frame each handed-in pad was masked (1) or not (0)
        int blocked_logs = 0;
    };
    Pc pc[2];
    pc[1].lag = 3;
    Pair::SimRun r = Pair::DefaultSim(0x9A05E000ULL);
    r.adaptive = false;
    r.delay = 2;
    r.frames = 4000;
    r.link.delay_ms = 20;
    r.link.jitter_ms = 4;
    for (int i = 0; i < 2; ++i) {
        r.filter[i] = [&pc, i, &sample](const Pair::Side& side, Pair::Input8 in) {
            Pc& p = pc[i];
            const int f = int(side.reached); // one pad state per frame
            p.gate.Update(sample(f - p.lag));
            // the pad presses OPTIONS on every 7th frame (the toy pad's own bits stay)
            if (f % 7 == 0)
                in.buttons = uint16_t(in.buttons | kOpt);
            if (p.gate.NoteBlocked(in.buttons))
                ++p.blocked_logs;
            in.buttons = p.gate.Mask(in.buttons);
            p.masked_at.push_back(p.gate.InFight() ? 1 : 0);
            return in;
        };
    }
    const auto res = Pair::RunSim(r);
    const auto o = Pair::Compare(*res.s0, *res.s1);
    CHECK(res.finished, "pair: finished (%d / %d)", res.s0->reached, res.s1->reached);
    CHECK(o.same_inputs && o.same_checksums, "pair: both PCs ran the same inputs and state: %s", o.why.c_str());
    CHECK(o.ownership, "pair: ownership: %s", o.why.c_str());
    std::string why;
    CHECK(Pair::ExactDelayOwnership(*res.s0, *res.s1, 2, why), "pair: PC 1's masked pad ran on both PCs: %s",
          why.c_str());
    CHECK(Pair::ExactDelayOwnership(*res.s1, *res.s0, 2, why), "pair: PC 2's masked pad ran on both PCs: %s",
          why.c_str());
    // what each PC handed in: no OPTIONS while its gate said fight
    for (int i = 0; i < 2; ++i) {
        const Pair::Side& s = i == 0 ? *res.s0 : *res.s1;
        int leaks = 0;
        for (size_t f = 0; f < s.given.size() && f < pc[i].masked_at.size(); ++f)
            if (pc[i].masked_at[f] && (s.given[f].buttons & kOpt))
                ++leaks;
        CHECK(leaks == 0, "PC %d: %d OPTIONS presses handed in during a fight", i + 1, leaks);
        CHECK(pc[i].blocked_logs == 2, "PC %d: one blocked-press log per fight (%d)", i + 1, pc[i].blocked_logs);
    }
    // what both games ran: OPTIONS in the menus, the post-fight menu and character select; never inside the fights
    // (frames well inside each window: the two PCs' views differ by `lag` and the input delay)
    const auto count = [&](const Pair::Side& s, int p, int from, int to) {
        int n = 0;
        for (int f = from; f < to && f < int(s.ran.size()); ++f)
            n += (s.ran[size_t(f)][size_t(p)].buttons & kOpt) != 0;
        return n;
    };
    for (int p = 0; p < 2; ++p) {
        for (const Pair::Side* s : {res.s0.get(), res.s1.get()}) {
            CHECK(count(*s, p, 20, 290) > 0, "player %d: OPTIONS reaches the menus", p + 1);
            CHECK(count(*s, p, 310, 1390) == 0, "player %d: no OPTIONS in fight 1 (incl. intro)", p + 1);
            CHECK(count(*s, p, 1400 + int(NoPause::kEndStill) + 10, 1790) > 0,
                  "player %d: OPTIONS reaches the post-fight menu", p + 1);
            CHECK(count(*s, p, 1810, 2190) > 0, "player %d: OPTIONS reaches character select", p + 1);
            CHECK(count(*s, p, 2210, 4000) == 0, "player %d: no OPTIONS in fight 2 (owner not found)", p + 1);
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestReadSample();
    TestGateSession();
    TestSetting();
    TestConfigText();
    TestPair();
    return Check::Finish("no_pause_test");
}
