// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/ghost/ghost_tune.h (ghost creative control, lane 2): the null tune is today's ghost bit for bit (the
// a36d112 policy's stream hashes) with exactly three draws per decision; every slider's effect is real and measured on a lab ghost whose
// choices are known; bans never pick a banned family (own and house ghost, mistakes too) and fall through the ladder; favourites, the
// opener and "punish with" raise their family; the clamps hold; Still you; the drill filter; family ids (shared vectors, stable across
// ACTN order); preview = policy weights; the optional tune / srcs sections. No game, no GPU.
//   ghost_tune_test <synth.jghost> <ghost_key_vectors.csv> [more .jghost files: the same invariants on real ghosts, e.g. house_39]
//   ghost_tune_test --family-vectors <synth.jghost>   (prints the "F," rows of ghost_key_vectors.csv)
#include "../ghost_tune.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>
static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace jgh;

static std::vector<uint8_t> slurp(const char* p)
{
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// ---- the stream scenario (BEGIN: the same text is in the golden maker built against the a36d112 header) ----
struct ScenRng { uint32_t s; uint32_t next() { s = s * 1103515245u + 12345u; return (s >> 8) & 0xFFFFFF; } };
// A varied synthetic fight: distances close to far, both fighters change state, both lose health now and then. Returns the FNV-1a 64 of
// the pad stream (buttons, dir, mag, cpu per tick); *dec = decisions.
template <class P> static uint64_t scen_run(P& p, int ticks, uint32_t rseed, uint32_t* dec)
{
    ScenRng r{ rseed };
    jgh::Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 400000; me.act = op.act = 0;
    const int32_t acts[] = { 0, 10, 23, 35, 88, 60, 50, 70 };
    uint64_t h = 1469598103934665603ull;
    float dist = 3;
    for (int t = 0; t < ticks; t++) {
        if (t % 7 == 0) { me.act = acts[r.next() % 7]; op.act = acts[r.next() % 8]; if (op.act == 70) op.act = 23; }
        if (t % 40 == 0) dist = (float)(r.next() % 3000) / 100.0f + 0.5f;
        if (r.next() % 50 == 0) me.act = 70;
        if (me.act == 70) me.hp -= 120;
        if (t % 23 == 0 && r.next() % 2) op.hp -= 700;
        if (me.hp < 100000) me.hp = 400000;
        if (op.hp < 100000) op.hp = 400000;
        me.x = 0; me.z = 0; me.yaw = 0; op.x = (float)((int)(r.next() % 200) - 100) / 100.0f; op.z = dist;
        const jgh::Out o = p.tick(me, op, (int32_t)(t * 3 % 9000));
        const uint32_t v = ((uint32_t)o.buttons << 16) | ((uint32_t)o.dir << 8) | ((uint32_t)o.mag << 4) | (o.cpu ? 1u : 0u);
        for (int i = 0; i < 4; i++) { h ^= (uint8_t)(v >> (8 * i)); h *= 1099511628211ull; }
    }
    *dec = p.stats().decisions;
    return h;
}
// ---- the stream scenario (END) ----

// the a36d112 Policy's hashes (scratch golden maker against the old header, 2026-11-30), for the synth ghost whose body SHA starts so
struct Golden { int level; uint64_t seed; int norep; bool house; bool ngram; uint64_t hash; uint32_t dec; };
static const uint8_t kSynthSha8[8] = { 0x76, 0xd3, 0x9a, 0x15, 0x00, 0xe5, 0xda, 0x0c };
static const Golden kSynthGold[] = {
    { 4, 1234ull, 0, false, true, 0xAC19FB6C6902EE68ull, 726 }, { 1, 77ull, 0, false, true, 0x7E4C1AC1C606097Bull, 694 },
    { 2, 5ull, 3, false, true, 0xA46CE3218AB1914Bull, 673 },    { 3, 99ull, 0, true, true, 0x7FF79E5CB49531B3ull, 667 },
    { 4, 31337ull, 2, true, false, 0x2FF8F2A9DEF7EC84ull, 711 } };
static const uint8_t kHouse39v4Sha8[8] = { 0xac, 0xba, 0x00, 0xa5, 0x4d, 0x27, 0x53, 0x91 };   // house_39_v4.jghost (a local house ghost, not in the repo: pass it with GHOST_TUNE_EXTRA)
static const Golden kHouse39Gold[] = {
    { 4, 1234ull, 0, false, true, 0x29B08AF39227F303ull, 610 }, { 1, 77ull, 0, false, true, 0xABDFBAABE701311Full, 584 },
    { 2, 5ull, 3, false, true, 0x364DF230497295A5ull, 576 },    { 3, 99ull, 0, true, true, 0xAEA2DBDF0BEE319Dull, 598 },
    { 4, 31337ull, 2, true, false, 0xFCD009A69F8C1B33ull, 611 } };
static constexpr uint64_t kSplitStep = 0x9E3779B97F4A7C15ull;

// ---- the lab ghost: every choice known ----
enum LabAct { aWait = 0, aWalkIn, aDashIn, aBackOff, aCircle, aLight1, aLight3, aHeavy, aSpecial, aJump, aJumpAtk, aGuard, kLabActs };
static Action mk(uint8_t cls, std::vector<Step> st)
{
    Action a; a.cls = cls; a.steps = (uint8_t)st.size(); a.ticks = 0;
    for (size_t i = 0; i < st.size(); i++) { a.s[i] = st[i]; a.ticks = (uint16_t)(a.ticks + st[i].ticks); }
    return a;
}
static const uint16_t SQ = 0x8000, TRI = 0x1000, CIR = 0x2000, X = 0x4000, R1 = 0x0800;
static std::vector<Action> lab_actions()
{
    return { mk(kNeutral, { { 0, 0, 0, 20 } }), mk(kNeutral, { { 0, 1, 2, 20 } }), mk(kMove, { { 0, 1, 2, 15 } }), mk(kMove, { { 0, 5, 2, 15 } }),
             mk(kMove, { { 0, 3, 2, 15 } }), mk(kLight, { { SQ, 0, 0, 4 }, { 0, 0, 0, 4 } }),
             mk(kLight, { { SQ, 0, 0, 3 }, { 0, 0, 0, 3 }, { SQ, 0, 0, 3 }, { 0, 0, 0, 3 }, { SQ, 0, 0, 3 }, { 0, 0, 0, 3 } }),
             mk(kHeavy, { { TRI, 0, 0, 6 }, { 0, 0, 0, 6 } }), mk(kSpecial, { { R1, 0, 0, 3 }, { (uint16_t)(R1 | CIR), 0, 0, 6 } }),
             mk(kAir, { { X, 0, 0, 10 } }), mk(kAir, { { X, 0, 0, 4 }, { SQ, 0, 0, 6 } }), mk(kGuard, { { R1, 0, 0, 18 } }) };
}
static int lab_count(int a, int d3v, int s, int o)
{
    static const int base[kLabActs] = { 20, 10, 12, 10, 8, 15, 8, 10, 8, 6, 6, 12 };
    int c = base[a] + ((a * 7 + d3v * 5 + s * 3 + o) % 5);
    if ((o == kLight || o == kHeavy || o == kSpecial) && a == aGuard) c += 6;
    return c;
}
// keys at levels 2 (D3 S O) and 3 (D3 S) for every situation; ngram after Light x1 / Light x3 when `ngram`
static Ghost lab_ghost(bool ngram, int seed_shift = 0)
{
    Ghost g; g.mask = kMaskAll; g.character = 39; g.level = 4; g.alias = "lab";
    for (uint32_t i = 0; i < 8; i++) g.move.push_back({ i, (uint8_t)i });
    g.act = lab_actions();
    for (int i = 0; i < 4; i++) { g.lev[i].temp = i == 0 ? 1.8f : i == 1 ? 1.4f : i == 2 ? 1.15f : 1.0f; g.lev[i].delay_mode = 2; g.lev[i].delay_add = 6;
                                   g.lev[i].mistakes = i == 0 ? 250 : 0; g.lev[i].punish = 0; }
    for (int lv = 2; lv <= 3; lv++) {
        std::vector<std::pair<uint64_t, std::vector<Choice>>> ents;
        for (int dr : { 0, 2, 4 }) for (int s = 0; s <= 6; s++) for (int o = (lv == 2 ? 0 : 15); o <= (lv == 2 ? 7 : 15); o++) {
            uint8_t f[kFeats]; for (int i = 0; i < kFeats; i++) f[i] = kU;
            f[fD] = (uint8_t)dr; f[fS] = (uint8_t)s; f[fO] = (uint8_t)o;
            std::vector<Choice> ch;
            for (int a = 0; a < kLabActs; a++) ch.push_back({ (uint16_t)a, (uint16_t)(lab_count(a, dr / 2, s, (o + seed_shift) & 7) + (lv == 3 ? 2 : 0)) });
            ents.push_back({ make_key(lv, f), ch });
        }
        std::sort(ents.begin(), ents.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& e : ents) {
            KeyEnt k; k.key = e.first; k.first = (uint32_t)g.choi.size(); k.n = (uint16_t)e.second.size(); unsigned tot = 0;
            for (const Choice& c : e.second) { g.choi.push_back(c); tot += c.count; }
            k.total = (uint16_t)tot; g.keys[lv].push_back(k);
        }
    }
    if (ngram) g.ngram = { { aLight1, aLight3, 12 }, { aLight1, aHeavy, 2 }, { aLight3, aSpecial, 8 } };
    return g;
}

// ---- measuring a fight ----
struct Meas {
    uint32_t dec = 0, picks = 0, cpu = 0, hold = 0, house = 0, mistake = 0, skips = 0, norep = 0;
    uint64_t rng_extra = 0;   // rng state - seed - 3 x decisions x step (0 = exactly three draws per decision)
    std::map<int, uint32_t> act;          // own action picks
    uint32_t by_band[3][kLabActs] = {}, band_n[3] = {};      // lab: picks per D3 band
    uint32_t atk_ctx[2][kLabActs] = {}, atk_n[2] = {};       // lab: picks when the player is (1) / is not (0) attacking
    uint32_t after_l1 = 0, after_l1_l3 = 0;                  // lab: picks right after Light x1 inside the hit window, of them Light x3
    int longest = 0;
    std::set<uint32_t> fams;               // families picked (own and house)
    std::vector<int> stream;
    double max_parity_err = 0; uint32_t parity_n = 0;
};
struct FightOpt { int ticks = 20000; uint32_t rseed = 3; bool hits = false; bool fixed = false; int fixed_d = 1, fixed_s = 0, fixed_o = 0; bool parity = false; };
static Meas fight(const Ghost& g, const Ghost* house, const Tune* t, const Filter* fl, int level, uint64_t seed, const FightOpt& fo)
{
    Policy p; p.reset(&g, house, level, seed); p.set_tune(t); p.set_filter(fl);
    Meas m; ScenRng r{ fo.rseed };
    Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 400000; me.act = 0; op.act = 0;
    static const float dists[3] = { 1.5f, 7.0f, 20.0f };
    int band = 0, last = -2, run = 0, prev_pick = -1; int64_t hit_at = -1000;
    for (int tk = 0; tk < fo.ticks; tk++) {
        if (fo.fixed) { band = fo.fixed_d; me.act = fo.fixed_s; op.act = fo.fixed_o; }
        else {
            if (tk % 90 == 0) band = (int)(r.next() % 3);
            if (tk % 60 == 0) op.act = (int32_t)(r.next() % 7);
            if (tk % 15 == 0) me.act = (int32_t)(r.next() % 7);
        }
        if (fo.hits && tk % 6 == 0) { op.hp -= 500; if (op.hp < 100000) op.hp = 400000; hit_at = tk; }
        me.x = me.z = 0; me.yaw = 0; op.x = 0; op.z = dists[band];
        Trace tr{}; bool dec = false;
        p.tick(me, op, 3000, &tr, &dec);
        if (!dec) continue;
        if (tr.src == kSrcCpu) m.cpu++;
        if (tr.src == kSrcHold) m.hold++;
        if (tr.src == kSrcHouse) m.house++;
        if (tr.src == kSrcMistake) m.mistake++;
        if (tr.action < 0) { m.stream.push_back(-1); continue; }
        const bool hs = (tr.action & 0x10000) != 0;
        const Ghost& src = hs ? *house : g;
        const int a = tr.action & 0xFFFF;
        m.picks++; m.stream.push_back(tr.action);
        m.fams.insert(family_id(src.act[a]));
        if (!hs) m.act[a]++;
        if (tr.action == last) run++; else { last = tr.action; run = 1; }
        if (run > m.longest) m.longest = run;
        if (!hs && g.alias == "lab" && tr.level == 2) {
            const int d3v = (int)(tr.key & 0xF), o = (int)((tr.key >> (4 * fO)) & 0xF);
            if (d3v < 3) { m.by_band[d3v][a]++; m.band_n[d3v]++; }
            const int at = (o == kLight || o == kHeavy || o == kSpecial) ? 1 : 0;
            m.atk_ctx[at][a]++; m.atk_n[at]++;
        }
        if (!hs && prev_pick == aLight1 && tk - hit_at <= 10) { m.after_l1++; if (a == aLight3) m.after_l1_l3++; }
        prev_pick = hs ? -1 : a;
        if (fo.parity && tr.src <= kSrcL3 && !hs) {   // preview = policy: the shared weights at the trace's entry give the pick's weight
            const KeyEnt* e = g.find(tr.level, tr.key);
            if (e) {
                double w[16]; const double s = entry_weights(t, fl, g, g, *e, tuned_temp(t, g, level), p.last_ctx(), w);
                double share = -1; for (unsigned j = 0; j < e->n; j++) if (g.choi[e->first + j].action == a) share = s > 0 ? w[j] / s : 0;
                const double err = std::fabs(share - tr.weight); if (err > m.max_parity_err) m.max_parity_err = err; m.parity_n++;
            }
        }
    }
    const Stats& st = p.stats();
    m.dec = st.decisions; m.skips = st.ban_skips; m.norep = st.no_repeat;
    m.rng_extra = p.rng_state() - seed - 3ull * st.decisions * kSplitStep;
    return m;
}
static double share_of(const Meas& m, std::initializer_list<int> acts) { uint32_t n = 0; for (int a : acts) { auto it = m.act.find(a); if (it != m.act.end()) n += it->second; } return m.picks ? double(n) / m.picks : 0; }
static double band_share(const Meas& m, int b, std::initializer_list<int> acts) { uint32_t n = 0; for (int a : acts) n += m.by_band[b][a]; return m.band_n[b] ? double(n) / m.band_n[b] : 0; }
static double ctx_share(const Meas& m, int at, std::initializer_list<int> acts) { uint32_t n = 0; for (int a : acts) n += m.atk_ctx[at][a]; return m.atk_n[at] ? double(n) / m.atk_n[at] : 0; }
// sum of several seeds' measurements
static Meas fights(const Ghost& g, const Ghost* house, const Tune* t, const Filter* fl, int level, const FightOpt& fo)
{
    Meas all;
    for (uint64_t seed : { 11ull, 22ull, 33ull, 44ull }) {
        FightOpt o = fo; o.rseed = (uint32_t)seed * 7 + 1;
        const Meas m = fight(g, house, t, fl, level, seed, o);
        all.dec += m.dec; all.picks += m.picks; all.cpu += m.cpu; all.hold += m.hold; all.house += m.house; all.mistake += m.mistake; all.skips += m.skips; all.norep += m.norep;
        all.rng_extra |= m.rng_extra;
        for (auto& kv : m.act) all.act[kv.first] += kv.second;
        for (int b = 0; b < 3; b++) { all.band_n[b] += m.band_n[b]; for (int a = 0; a < kLabActs; a++) all.by_band[b][a] += m.by_band[b][a]; }
        for (int c = 0; c < 2; c++) { all.atk_n[c] += m.atk_n[c]; for (int a = 0; a < kLabActs; a++) all.atk_ctx[c][a] += m.atk_ctx[c][a]; }
        all.after_l1 += m.after_l1; all.after_l1_l3 += m.after_l1_l3; all.longest = std::max(all.longest, m.longest);
        all.fams.insert(m.fams.begin(), m.fams.end());
        all.max_parity_err = std::max(all.max_parity_err, m.max_parity_err); all.parity_n += m.parity_n;
    }
    return all;
}
static Tune steps(int s0, int s1 = 0, int s2 = 0, int s3 = 0, int s4 = 0, int s5 = 0, int s6 = 0)
{
    Tune t; const int v[kSliders] = { s0, s1, s2, s3, s4, s5, s6 };
    for (int i = 0; i < kSliders; i++) t.step[i] = (int8_t)v[i];
    tune_from_steps(&t); tune_clamp(&t);
    return t;
}
static Tune one(int slider, int step) { int v[kSliders] = {}; v[slider] = step; return steps(v[0], v[1], v[2], v[3], v[4], v[5], v[6]); }
static FamilyRule rule(uint32_t fam, uint8_t use, uint8_t opener = 100, uint8_t pun = 100) { FamilyRule r; r.family = fam; r.use = use; r.opener = opener; r.punish = pun; return r; }

// the tune section appended to a ghost file (format 2, resealed), as the builder would write it
static std::vector<uint8_t> with_section(const std::vector<uint8_t>& src, const char* t, const std::vector<uint8_t>& data)
{
    std::vector<uint8_t> d(src.begin(), src.begin() + kHeader);
    const uint8_t* b = src.data() + kHeader; const uint32_t cnt = rd16(b);
    std::vector<uint8_t> body; put16v(body, (uint16_t)(cnt + 1)); put16v(body, 0);
    const size_t old_tab = 4 + 12 * cnt, new_tab = old_tab + 12;
    for (uint32_t i = 0; i < cnt; i++) { const uint8_t* e = b + 4 + 12 * i; put32v(body, rd32(e)); put32v(body, rd32(e + 4) + 12); put32v(body, rd32(e + 8)); }
    const uint32_t rest = (uint32_t)(src.size() - kHeader - old_tab);
    put32v(body, tag(t)); put32v(body, (uint32_t)(new_tab + rest)); put32v(body, (uint32_t)data.size());
    body.insert(body.end(), b + old_tab, b + old_tab + rest);
    body.insert(body.end(), data.begin(), data.end());
    d.insert(d.end(), body.begin(), body.end());
    for (int i = 0; i < 4; i++) d[80 + i] = (uint8_t)(body.size() >> (8 * i));
    d[8] = 2; d[9] = 0;
    JStars::Sha256 h; h.update(d.data() + kHeader, d.size() - kHeader); const JStars::Sha256Digest dg = h.finish(); std::memcpy(d.data() + 84, dg.data(), 32);
    return d;
}

static std::string steps_text(const Action& a)
{
    std::string s;
    for (int i = 0; i < a.steps; i++) { char b[32]; std::snprintf(b, sizeof b, "%s%04x:%u:%u:%u", i ? " " : "", a.s[i].buttons, a.s[i].dir, a.s[i].mag, a.s[i].ticks); s += b; }
    return s;
}

// the invariants that hold on any ghost (synth, house_39, ...)
static void any_ghost(const Ghost& g, const char* name)
{
    FightOpt fo; fo.ticks = 12000;
    // null / off / neutral tune: the same stream as no tune at all, three draws per decision
    Tune off; Tune neutral = steps(0);
    for (uint64_t seed : { 5ull, 1234ull }) for (int lv : { 1, 4 }) {
        Policy a, b, c, d; a.reset(&g, &g, lv, seed); b.reset(&g, &g, lv, seed); b.set_tune(nullptr); c.reset(&g, &g, lv, seed); c.set_tune(&off);
        d.reset(&g, &g, lv, seed); d.set_tune(&neutral);
        uint32_t na, nb, nc, nd; const uint64_t ha = scen_run(a, 8000, 9, &na), hb = scen_run(b, 8000, 9, &nb), hc = scen_run(c, 8000, 9, &nc), hd = scen_run(d, 8000, 9, &nd);
        CHECK(ha == hb && ha == hc && na == nb && na == nc);
        CHECK(a.rng_state() - seed == 3ull * na * kSplitStep);
        CHECK(hd == ha && nd == na);   // "Like me" (a neutral tune that is on): also the same stream
        CHECK(d.rng_state() - seed == 3ull * nd * kSplitStep);
    }
    // a tune changes the weights only: deterministic per seed, three draws per decision, and a banned family never plays
    const auto sh = family_shares(g);
    std::vector<std::pair<double, uint32_t>> fs; for (auto& kv : sh) fs.push_back({ kv.second, kv.first });
    std::sort(fs.rbegin(), fs.rend());
    Tune bt = steps(2, 1, 1, 0, 1, 1, -1);
    double banned = 0;
    for (size_t i = 0; i < fs.size(); i++) if (i % 2 == 0 && banned + fs[i].first <= kBanCap) { bt.fam.push_back(rule(fs[i].second, kUseNever)); banned += fs[i].first; }
    tune_clamp(&bt, g);
    std::set<uint32_t> ban; for (auto& r : bt.fam) if (r.use == kUseNever) ban.insert(r.family);
    const Meas m1 = fights(g, &g, &bt, nullptr, 4, fo), m2 = fights(g, &g, &bt, nullptr, 4, fo), me = fights(g, &g, &bt, nullptr, 1, fo);
    bool none = true; for (uint32_t f : m1.fams) if (ban.count(f)) none = false;
    for (uint32_t f : me.fams) if (ban.count(f)) none = false;
    CHECK(!ban.empty() && none);
    CHECK(m1.stream == m2.stream && m1.rng_extra == 0 && me.rng_extra == 0);
    CHECK(ban_share(g, bt) <= kBanCap + 1e-9);
    const Likeness lk = likeness(g, &g, bt, 4), l0 = likeness(g, &g, neutral, 4);
    CHECK(l0.still_you == 1.0 && lk.still_you < 1.0 && lk.still_you > 0.3 && lk.keys == g.keys[finest_level(g)].size());
    std::printf("%s: %zu families, %zu banned (%.0f%% of decisions); %u decisions none banned, mistakes %u; Still you %.0f%%, CPU fills %.1f%%\n", name, sh.size(), ban.size(),
                100 * ban_share(g, bt), m1.dec, me.mistake, 100 * lk.still_you, 100 * lk.cpu_fill);
    // tune_weight is 0 or within 0.25..4 for every action in every context, for extreme tunes
    Tune ex = steps(3, 3, 3, 3, -3, 3, 3); for (auto& r : ex.cls_band) for (float& v : r) v = 1e9f; ex.dir_band[0][0] = -5; ex.guard_when_attacked = std::nanf("");
    for (auto& kv : sh) ex.fam.push_back(rule(kv.first, kUseFav3, 255, 255));
    tune_clamp(&ex);
    bool in = true;
    for (const Action& a : g.act) for (int dband : { 0, 1, 2, 3, 4, 5, 15 }) for (int o = 0; o < 16; o++) for (int pc : { -1, 0, 2, 6 }) for (bool wh : { false, true }) {
        const double w = tune_weight(ex, g, a, dband, o, pc, wh); if (!(w == 0 || (w >= kMulLo && w <= kMulHi))) in = false; }
    CHECK(in);
}

int main(int argc, char** argv)
{
    if (argc >= 3 && std::string(argv[1]) == "--family-vectors") {   // the rows for ghost_key_vectors.csv
        const std::vector<uint8_t> d = slurp(argv[2]); Ghost g; std::string w;
        if (!load(d.data(), d.size(), &g, &w)) { std::printf("load: %s\n", w.c_str()); return 2; }
        std::printf("# family vectors (ghost_tune.h family_id): F,class,steps (buttons hex:dir:mag:ticks, space separated),family hex\n");
        std::vector<Action> all = lab_actions(); all.insert(all.end(), g.act.begin(), g.act.end());
        std::srand(17);
        for (int i = 0; i < 24; i++) {   // random chunks: every button kind, directions, string lengths
            static const uint16_t bt[] = { 0, SQ, TRI, CIR, X, R1, 0x0400, 0x0100, 0x0200, (uint16_t)(R1 | SQ), (uint16_t)(R1 | TRI), (uint16_t)(0x0400 | CIR), (uint16_t)(SQ | TRI) };
            std::vector<Step> st; const int n = 1 + std::rand() % 6;
            for (int k = 0; k < n; k++) { const uint8_t dir = (uint8_t)(std::rand() % 9); st.push_back({ bt[std::rand() % 13], dir, (uint8_t)(dir ? 1 + std::rand() % 2 : 0), (uint8_t)(1 + std::rand() % 12) }); }
            all.push_back(mk((uint8_t)(std::rand() % 7), st));
        }
        std::set<std::string> seen;
        for (const Action& a : all) { char b[600]; std::snprintf(b, sizeof b, "F,%u,%s,%08x", a.cls, steps_text(a).c_str(), family_id(a)); if (seen.insert(b).second) std::printf("%s\n", b); }
        return 0;
    }
    if (argc < 3) { std::printf("usage: ghost_tune_test synth.jghost ghost_key_vectors.csv [more.jghost ...]\n"); return 2; }
    const std::vector<uint8_t> good = slurp(argv[1]);
    Ghost g; std::string why;
    CHECK(load(good.data(), good.size(), &g, &why)); if (!why.empty()) std::printf("load: %s\n", why.c_str());

    // ---- 1. the null tune is the a36d112 ghost, bit for bit (golden stream hashes) ----
    auto golden = [&](const Ghost& gh, const Golden* gd, size_t n, const char* name) {
        int ok = 0;
        for (size_t i = 0; i < n; i++) {
            const Golden& c = gd[i];
            for (int mode = 0; mode < 3; mode++) {   // 0 never set, 1 set_tune(nullptr) + set_filter(nullptr), 2 a tune and filter that are off
                Tune off; Filter foff;
                Policy p; p.reset(&gh, c.house ? &gh : nullptr, c.level, c.seed); p.set_no_repeat(c.norep); p.set_ngram(c.ngram);
                if (mode == 1) { p.set_tune(nullptr); p.set_filter(nullptr); }
                if (mode == 2) { p.set_tune(&off); p.set_filter(&foff); }
                uint32_t dec = 0; const uint64_t h = scen_run(p, 12000, 7, &dec);
                const bool same = h == c.hash && dec == c.dec && p.rng_state() - c.seed == 3ull * dec * kSplitStep;
                CHECK(same); ok += same;
            }
        }
        std::printf("null tune vs the a36d112 policy (%s): %d of %zu streams bit-identical, three draws per decision\n", name, ok, 3 * n);
    };
    if (!std::memcmp(g.sha, kSynthSha8, 8)) golden(g, kSynthGold, sizeof kSynthGold / sizeof kSynthGold[0], "synth");
    else std::printf("note: the synth ghost's body changed (ghost_build.py synth); its golden hashes need the golden maker again\n");

    // ---- 2. family ids: the shared vectors, the Python reference rule (ghost_tune_test.sh), stable across ACTN order ----
    {
        std::ifstream f(argv[2]); std::string line; int n = 0, bad = 0;
        while (std::getline(f, line)) {
            if (line.size() < 2 || line[0] != 'F' || line[1] != ',') continue;
            std::vector<std::string> c; std::stringstream ss(line); std::string x; while (std::getline(ss, x, ',')) c.push_back(x);
            if (c.size() != 4) { bad++; continue; }
            std::vector<Step> st; std::stringstream ps(c[2]); std::string tok;
            while (ps >> tok) { std::vector<std::string> q; std::stringstream qs(tok); std::string y; while (std::getline(qs, y, ':')) q.push_back(y);
                                if (q.size() == 4) st.push_back({ (uint16_t)std::stoul(q[0], nullptr, 16), (uint8_t)std::stoul(q[1]), (uint8_t)std::stoul(q[2]), (uint8_t)std::stoul(q[3]) }); }
            const Action a = mk((uint8_t)std::stoi(c[1]), st);
            if (family_id(a) != (uint32_t)std::stoul(c[3], nullptr, 16)) { bad++; if (bad < 4) std::printf("family mismatch: %s -> %08x\n", line.c_str(), family_id(a)); }
            n++;
        }
        CHECK(n >= 30 && bad == 0);
        std::printf("family vectors: %d rows, %d mismatches\n", n, bad);
        // the same move in another ACTN order (a rebuild re-indexes) has the same family and the same shares
        Ghost p = g; std::vector<int> perm(p.act.size()); for (size_t i = 0; i < perm.size(); i++) perm[i] = (int)(perm.size() - 1 - i);
        for (size_t i = 0; i < perm.size(); i++) p.act[perm[i]] = g.act[i];
        for (Choice& c : p.choi) c.action = (uint16_t)perm[c.action];
        bool same = true; for (size_t i = 0; i < g.act.size(); i++) same = same && family_id(g.act[i]) == family_id(p.act[perm[i]]);
        CHECK(same && family_shares(g) == family_shares(p));
        // families are the reply words' grouping: same class, direction group, first press, modifier and press bucket = one family
        const std::vector<Action> la = lab_actions(); std::set<uint32_t> lf; for (const Action& a : la) lf.insert(family_id(a));
        CHECK(lf.size() == la.size());   // the lab's 12 moves are 12 families
        Action l1b = la[aLight1]; l1b.s[1].ticks = 9; l1b.ticks = 13; CHECK(family_id(l1b) == family_id(la[aLight1]));   // timing is not the move
        Action l1d = la[aLight1]; l1d.s[0].dir = 2; l1d.s[0].mag = 2; CHECK(family_id(l1d) != family_id(la[aLight1]));     // "Light in" is another
        CHECK(act_info(la[aLight3]).presses == 3 && act_info(la[aSpecial]).mod == R1 && act_info(la[aSpecial]).first == CIR && act_info(la[aBackOff]).dirg == 3);
        CHECK(!is_attack(act_info(la[aJump])) && is_attack(act_info(la[aJumpAtk])));
        for (const Action& a : g.act) CHECK(family_id(a) != 0);
    }

    // ---- 3. every slider's effect is real and measurable (the lab ghost, four seeds x 20000 ticks) ----
    const Ghost lab = lab_ghost(false), labn = lab_ghost(true), labh = lab_ghost(false, 3);
    FightOpt fo;
    const Tune t0 = steps(0);
    const Meas base = fights(lab, nullptr, nullptr, nullptr, 4, fo), base0 = fights(lab, nullptr, &t0, nullptr, 4, fo);
    CHECK(base.stream == base0.stream && base.rng_extra == 0 && base.picks > 2000);
    const std::initializer_list<int> kAtk = { aLight1, aLight3, aHeavy, aSpecial, aJumpAtk }, kIn = { aWalkIn, aDashIn };
    std::printf("lab ghost, slider effects (share of picks, step 0 -> step):\n");
    {   // Aggression: attacks and approach up at +3, down at -3
        const Tune tp = one(kAggr, 3), tm = one(kAggr, -3);
        const Meas mp = fights(lab, nullptr, &tp, nullptr, 4, fo), mm = fights(lab, nullptr, &tm, nullptr, 4, fo);
        const double a0 = share_of(base, kAtk), ap = share_of(mp, kAtk), am = share_of(mm, kAtk);
        // approach: moving in, of the movement picks (moving in / waiting / backing off / circling)
        const double i0 = share_of(base, kIn) / share_of(base, { aWait, aWalkIn, aDashIn, aBackOff, aCircle }), ip = share_of(mp, kIn) / share_of(mp, { aWait, aWalkIn, aDashIn, aBackOff, aCircle });
        const double w0 = share_of(base, { aWait }), wp = share_of(mp, { aWait });
        std::printf("  Aggression +3: attacks %.1f%% -> %.1f%% (-3: %.1f%%), approach (moving in, of the movement) %.1f%% -> %.1f%%, waiting %.1f%% -> %.1f%%\n", 100 * a0, 100 * ap, 100 * am, 100 * i0, 100 * ip, 100 * w0, 100 * wp);
        CHECK(ap > a0 * 1.3 && am < a0 * 0.75 && ip > i0 && wp < w0 * 0.6 && mp.rng_extra == 0);
    }
    {   // Defence: guard while attacked up; not while the player is not attacking
        const Tune tp = one(kDef, 3), tm = one(kDef, -3);
        const Meas mp = fights(lab, nullptr, &tp, nullptr, 4, fo), mm = fights(lab, nullptr, &tm, nullptr, 4, fo);
        const double g0 = ctx_share(base, 1, { aGuard }), gp = ctx_share(mp, 1, { aGuard }), gm = ctx_share(mm, 1, { aGuard });
        const double n0 = ctx_share(base, 0, { aGuard }), np = ctx_share(mp, 0, { aGuard });
        std::printf("  Defence +3: guard while attacked %.1f%% -> %.1f%% (-3: %.1f%%); not attacked %.1f%% -> %.1f%%\n", 100 * g0, 100 * gp, 100 * gm, 100 * n0, 100 * np);
        CHECK(gp > g0 * 1.6 && gm < g0 * 0.6 && std::fabs(np - n0) < 0.02);
    }
    {   // Combo continuation: after Light x1 inside the hit window, Light x3 (the player's own follow-up) up; beta 0 = the plain share
        FightOpt fh = fo; fh.hits = true;
        const Tune tp = one(kCmbCont, 3), tm = one(kCmbCont, -3);
        const Meas b = fights(labn, nullptr, nullptr, nullptr, 4, fh), mp = fights(labn, nullptr, &tp, nullptr, 4, fh), mm = fights(labn, nullptr, &tm, nullptr, 4, fh);
        const double s0 = b.after_l1 ? double(b.after_l1_l3) / b.after_l1 : 0, sp = mp.after_l1 ? double(mp.after_l1_l3) / mp.after_l1 : 0, sm = mm.after_l1 ? double(mm.after_l1_l3) / mm.after_l1 : 0;
        std::printf("  Combo continuation +3: Light x3 after Light x1 (hit window) %.1f%% -> %.1f%% (-3: %.1f%%), beta %.2f / %.2f, window %d\n", 100 * s0, 100 * sp, 100 * sm, tp.ngram_beta, tm.ngram_beta, tp.ngram_window);
        CHECK(b.after_l1 > 100 && sp > s0 + 0.1 && sm < s0 - 0.1 && tp.ngram_window == 18 && tm.ngram_beta < 0.05f);
    }
    {   // Combo length: 3+ presses up, single presses down
        const Tune tp = one(kCmbLen, 3);
        const Meas mp = fights(lab, nullptr, &tp, nullptr, 4, fo);
        const double l30 = share_of(base, { aLight3 }), l3p = share_of(mp, { aLight3 }), l10 = share_of(base, { aLight1 }), l1p = share_of(mp, { aLight1 });
        std::printf("  Combo length +3: Light x3 %.1f%% -> %.1f%%, Light x1 %.1f%% -> %.1f%%\n", 100 * l30, 100 * l3p, 100 * l10, 100 * l1p);
        CHECK(l3p > l30 * 1.8 && l1p < l10 * 0.8);
    }
    {   // Variety: + caps a repeated pick (one unchanging situation); - sharpens the mix (the top choice up)
        FightOpt ff = fo; ff.fixed = true; ff.fixed_d = 0; ff.fixed_s = 0; ff.fixed_o = 0; ff.ticks = 8000;
        const Tune tp = one(kVar, 3), tm = one(kVar, -3);
        const Meas b = fights(lab, nullptr, nullptr, nullptr, 4, ff), mp = fights(lab, nullptr, &tp, nullptr, 4, ff), mm = fights(lab, nullptr, &tm, nullptr, 4, ff);
        const double top0 = share_of(b, { aWait }), topm = share_of(mm, { aWait });
        std::printf("  Variety +3: longest run of one pick %d -> %d (left out %u times); -3: the top choice %.1f%% -> %.1f%%\n", b.longest, mp.longest, mp.norep, 100 * top0, 100 * topm);
        CHECK(mp.norep > 0 && mp.longest <= 2 && mp.longest < std::max(b.longest, 3) && topm > top0 * 1.05);
    }
    {   // Risk: Bold = Heavy / Special up close up, punish learning less strict; Safe the reverse
        const Tune tp = one(kRisk, 3), tm = one(kRisk, -3);
        const Meas mp = fights(lab, nullptr, &tp, nullptr, 4, fo);
        const double h0 = band_share(base, 0, { aHeavy, aSpecial }), hp = band_share(mp, 0, { aHeavy, aSpecial }), hmid0 = band_share(base, 1, { aHeavy, aSpecial }), hmidp = band_share(mp, 1, { aHeavy, aSpecial });
        Ghost gp = lab; gp.lev[3].punish = 50;
        std::printf("  Risk +3: Heavy / Special up close %.1f%% -> %.1f%% (mid %.1f%% -> %.1f%%); punish factor 0.50 -> %.2f (Safe %.2f); temperature 1.00 -> %.2f\n",
                    100 * h0, 100 * hp, 100 * hmid0, 100 * hmidp, tuned_punish(&tp, gp, 4) / 100.0, tuned_punish(&tm, gp, 4) / 100.0, tuned_temp(&tp, gp, 4));
        CHECK(hp > h0 * 1.6 && tuned_punish(&tp, gp, 4) == 80 && tuned_punish(&tm, gp, 4) == 35 && tuned_punish(&tp, lab, 4) == 0 && tuned_temp(&tp, gp, 4) > 1.25f);
    }
    {   // Range: + Rushdown (moving in at mid / far, attacks up close); - Zoner (Special and backing off far, backing off close)
        const Tune tr = one(kRange, 3), tz = one(kRange, -3);
        const Meas mr = fights(lab, nullptr, &tr, nullptr, 4, fo), mz = fights(lab, nullptr, &tz, nullptr, 4, fo);
        const double in0 = band_share(base, 2, kIn), inr = band_share(mr, 2, kIn), ac0 = band_share(base, 0, kAtk), acr = band_share(mr, 0, kAtk);
        const double sp0 = band_share(base, 2, { aSpecial }), spz = band_share(mz, 2, { aSpecial }), bo0 = band_share(base, 2, { aBackOff }), boz = band_share(mz, 2, { aBackOff });
        std::printf("  Range +3 (Rushdown): moving in far %.1f%% -> %.1f%%, attacks close %.1f%% -> %.1f%%; -3 (Zoner): Special far %.1f%% -> %.1f%%, back off far %.1f%% -> %.1f%%\n",
                    100 * in0, 100 * inr, 100 * ac0, 100 * acr, 100 * sp0, 100 * spz, 100 * bo0, 100 * boz);
        CHECK(inr > in0 * 1.5 && acr > ac0 * 1.2 && spz > sp0 * 1.8 && boz > bo0 * 1.8);
    }

    // ---- 4. bans, favourites, the opener, "punish with"; the all-zero ladder skip ----
    {
        const std::vector<Action> la = lab_actions();
        Tune tb = steps(0); tb.fam = { rule(family_id(la[aLight1]), kUseNever), rule(family_id(la[aHeavy]), kUseNever) }; tune_clamp(&tb);
        std::set<uint32_t> ban = { family_id(la[aLight1]), family_id(la[aHeavy]) };
        const Meas m = fights(lab, &labh, &tb, nullptr, 4, fo), me = fights(lab, &labh, &tb, nullptr, 1, fo);   // level 1: mistakes too
        bool none = true; for (uint32_t f : m.fams) if (ban.count(f)) none = false; for (uint32_t f : me.fams) if (ban.count(f)) none = false;
        CHECK(none && me.mistake > 100 && m.rng_extra == 0 && me.rng_extra == 0);
        // all-zero skip: an exact entry that has only banned choices goes down the ladder (L2 -> L3), then the house ghost, then the CPU
        Ghost one_key = lab;
        { uint8_t f[kFeats]; for (int i = 0; i < kFeats; i++) f[i] = kU; f[fD] = 0; f[fS] = 0; f[fO] = 0;
          KeyEnt* e = const_cast<KeyEnt*>(one_key.find(2, make_key(2, f)));
          CHECK(e != nullptr);
          if (e) { e->n = 1; one_key.choi[e->first].action = aLight1; one_key.choi[e->first].count = 40; e->total = 40; } }
        FightOpt ff = fo; ff.fixed = true; ff.fixed_d = 0; ff.fixed_s = 0; ff.fixed_o = 0; ff.ticks = 3000;
        const Meas plain = fights(one_key, nullptr, nullptr, nullptr, 4, ff), skip = fights(one_key, nullptr, &tb, nullptr, 4, ff);
        CHECK(share_of(plain, { aLight1 }) == 1.0 && skip.skips > 50 && share_of(skip, { aLight1 }) == 0 && skip.picks == skip.dec);
        // every family of the lab banned: L2, L3 skip to the house ghost (whose answers are banned too) and then the CPU
        Tune all = steps(0); for (const Action& a : la) all.fam.push_back(rule(family_id(a), kUseNever)); tune_clamp(&all);
        const Meas mc = fights(lab, &labh, &all, nullptr, 4, ff);
        CHECK(mc.picks == 0 && mc.cpu == mc.dec && mc.house == 0);
        const Likeness lc = likeness(lab, &labh, all, 4);
        CHECK(lc.cpu_fill == 1.0 && lc.still_you == 0.0);
        Tune capped = all; CHECK(tune_clamp(&capped, lab) > 0 && ban_share(lab, capped) <= kBanCap + 1e-9);
        // the cap lifts the rarest bans first: of the banned families, the ones left are among the most used
        {
            const auto sh = family_shares(lab); double minkept = 1, maxlifted = 0;
            std::set<uint32_t> kept; for (auto& r : capped.fam) if (r.use == kUseNever) kept.insert(r.family);
            for (auto& kv : sh) { if (kept.count(kv.first)) minkept = std::min(minkept, kv.second); else maxlifted = std::max(maxlifted, kv.second); }
            CHECK(!kept.empty() && minkept >= maxlifted - 1e-12);
        }
        std::printf("bans: %u + %u decisions (with mistakes), never a banned family; all-zero entry skipped %u times; all banned = CPU %u of %u; cap leaves %.0f%% banned\n",
                    m.dec, me.dec, skip.skips, mc.cpu, mc.dec, 100 * ban_share(lab, capped));
        // favourites raise the share; Less lowers it
        Tune tf = steps(0); tf.fam = { rule(family_id(la[aHeavy]), kUseFav3) }; tune_clamp(&tf);
        Tune tl = steps(0); tl.fam = { rule(family_id(la[aHeavy]), kUseLess) }; tune_clamp(&tl);
        const Meas mf = fights(lab, nullptr, &tf, nullptr, 4, fo), ml = fights(lab, nullptr, &tl, nullptr, 4, fo);
        const double h0 = share_of(base, { aHeavy }), hf = share_of(mf, { aHeavy }), hl = share_of(ml, { aHeavy });
        std::printf("favourite Heavy x3: %.1f%% -> %.1f%% (Less: %.1f%%)\n", 100 * h0, 100 * hf, 100 * hl);
        CHECK(hf > h0 * 2.0 && hl < h0 * 0.7);
        // the opener: only as the first hit of an exchange (after Neutral / Move / Guard), and only attacks
        Tune to = steps(0); to.fam = { rule(family_id(la[aSpecial]), kUseNormal, 200) }; tune_clamp(&to);
        CHECK(tune_weight(to, lab, la[aSpecial], 1, kNeutral, kNeutral, false) == 2.0 && tune_weight(to, lab, la[aSpecial], 1, kNeutral, kLight, false) == 1.0
              && tune_weight(to, lab, la[aSpecial], 1, kNeutral, -1, false) == 2.0);
        const Meas mo = fights(lab, nullptr, &to, nullptr, 4, fo);
        CHECK(share_of(mo, { aSpecial }) > share_of(base, { aSpecial }) * 1.3);
        // punish with: when the player's attack just whiffed, up close or mid (D <= 2)
        Tune tpw = steps(0); tpw.fam = { rule(family_id(la[aHeavy]), kUseNormal, 100, 200) }; tune_clamp(&tpw);
        CHECK(tune_weight(tpw, lab, la[aHeavy], 1, kNeutral, kLight, true) == 2.0 && tune_weight(tpw, lab, la[aHeavy], 1, kNeutral, kLight, false) == 1.0
              && tune_weight(tpw, lab, la[aHeavy], 4, kNeutral, kLight, true) == 1.0);
        // the policy sees a whiff: the player attacks, stops, the ghost was not hurt
        Policy p; p.reset(&lab, nullptr, 4, 8); p.set_tune(&tpw); Obs me2, op2; me2.ok = op2.ok = true; me2.hp = op2.hp = me2.hp_max = op2.hp_max = 1000; op2.z = 1.5f;
        bool saw = false;
        for (int t = 0; t < 400; t++) { op2.act = (t / 30) % 2 ? kLight : kNeutral; Trace tr{}; bool dec = false; p.tick(me2, op2, 0, &tr, &dec); if (dec && p.last_ctx().whiffed) saw = true; }
        CHECK(saw);
    }

    // ---- 5. clamps (design 9.1) ----
    {
        std::srand(3); bool ok = true;
        for (int i = 0; i < 2000; i++) {
            Tune t; for (int s = 0; s < kSliders; s++) t.step[s] = (int8_t)(std::rand() % 21 - 10);
            tune_from_steps(&t);
            for (auto& r : t.cls_band) for (float& v : r) v = (float)(std::rand() % 1000) / 37.0f - 3;
            t.guard_when_attacked = i % 7 ? 1e6f : std::nanf(""); t.temp_mul = (float)(std::rand() % 100) / 10.0f; t.ngram_beta = 99; t.ngram_window = 400; t.no_repeat = 1; t.repeat_close = 5;
            t.lvl[i % 4].react = -100; t.lvl[(i + 1) % 4].temp_x100 = 5; t.lvl[(i + 2) % 4].punish = 200;
            t.fam.push_back(rule(5, 9, 1, 255)); t.fam.push_back(rule(5, kUseFav2)); t.fam.push_back(rule(3, kUseNever));
            tune_clamp(&t);
            for (int s = 0; s < kSliders; s++) ok = ok && t.step[s] >= -3 && t.step[s] <= 3;
            for (auto& r : t.cls_band) for (float v : r) ok = ok && v >= 0.25f && v <= 4.0f;
            ok = ok && t.guard_when_attacked >= 0.25f && t.guard_when_attacked <= 4.0f && t.temp_mul >= 0.25f && t.temp_mul <= 4.0f && t.ngram_beta <= 4.0f && t.ngram_window <= 31;
            ok = ok && t.no_repeat == 2 && t.repeat_close <= 1.0f;
            for (const LevelOverride& l : t.lvl) ok = ok && l.react >= -3 && l.react <= 6 && (l.temp_x100 == 0 || l.temp_x100 >= 80) && (l.punish == 0xFF || l.punish <= 100);
            ok = ok && t.fam.size() == 2 && t.fam[0].family == 3 && t.fam[1].family == 5 && t.fam[1].use == kUseFav2;   // sorted, one per family, the last wins
        }
        CHECK(ok);
        // the temperature floor 0.8 (never under the level's own, when that is lower); the reaction floor 6 ticks
        Tune cold = steps(0, 0, 0, 0, -3, -3, 0);
        CHECK(tuned_temp(&cold, lab, 4) == 0.8f && tuned_temp(&cold, lab, 1) >= 0.8f && tuned_temp(nullptr, lab, 4) == 1.0f);
        Ghost low = lab; low.lev[3].temp = 0.5f; CHECK(tuned_temp(&cold, low, 4) == 0.5f);
        Tune fast = steps(0); fast.lvl[3].react = -3; Tune slow = steps(0); slow.lvl[3].react = 6;
        CHECK(tuned_delay(&fast, 4, 8) == 6 && tuned_delay(&fast, 4, 12) == 9 && tuned_delay(&fast, 4, 4) == 4 && tuned_delay(&slow, 4, 8) == 14 && tuned_delay(nullptr, 4, 3) == 3);
        // the policy keeps the floor: a fast level-4 tune on the lab (fixed delay 6) still waits 6 ticks
        Policy p; p.reset(&lab, nullptr, 4, 2); p.set_tune(&fast); Obs a, b; a.ok = b.ok = true; a.hp = b.hp = a.hp_max = b.hp_max = 9; b.z = 2;
        int mind = 99; for (int t = 0; t < 600; t++) { Trace tr{}; bool dec = false; p.tick(a, b, 0, &tr, &dec); if (dec) mind = std::min(mind, (int)tr.delay); }
        CHECK(mind == 6);
        // one slider step is x1.4 (+3 about x2.7), everything 0.25..4
        const Tune ag = one(kAggr, 3);
        CHECK(std::fabs(ag.cls_band[1][kLight] - 2.744f) < 1e-3f && std::fabs(ag.cls_band[1][kNeutral] - 1 / 2.744f) < 1e-3f);
    }

    // ---- 6. Still you (expected value, deterministic) ----
    {
        struct P { const char* name; Tune t; } pr[] = { { "Like me", steps(0) }, { "More aggressive", steps(2, -1, 1, 1, 0, 1, 1) }, { "Defensive", steps(-1, 2, 0, 0, 0, -1, 0) },
                                                        { "Combo heavy", steps(1, 0, 3, 3, 0, 0, 0) }, { "Zoner", steps(-1, 1, 0, 0, 0, -1, -2) }, { "Wild", steps(0, 0, 0, 0, 3, 1, 0) } };
        std::printf("Still you (lab, Full):");
        for (auto& x : pr) { const Likeness l = likeness(lab, nullptr, x.t, 4); std::printf(" %s %.0f%%", x.name, 100 * l.still_you); CHECK(l.still_you >= 0.6 && l.still_you <= 1.0); }
        std::printf("\n");
        CHECK(likeness(lab, nullptr, pr[0].t, 4).still_you == 1.0 && likeness(lab, nullptr, pr[2].t, 4).still_you < 1.0);
        double last = 1.01; bool mono = true;
        for (int s = 0; s <= 3; s++) { const double v = likeness(lab, nullptr, one(kAggr, s), 4).still_you; mono = mono && v <= last + 1e-12; last = v; }
        CHECK(mono && last < 0.95);
        CHECK(likeness(lab, nullptr, one(kAggr, 3), 4).still_you == likeness(lab, nullptr, one(kAggr, 3), 4).still_you);   // deterministic
        // Variety+ changes no share in expectation (it acts on runs); a lower temperature does
        CHECK(likeness(lab, nullptr, one(kVar, 3), 4).still_you == 1.0 && likeness(lab, nullptr, one(kVar, -3), 4).still_you < 1.0);
        // an expected-value prediction agrees with the fight: Aggression +3's attack share
        double pa = 0, wsum = 0;
        for (const KeyEnt& k : lab.keys[2]) { uint8_t f[kFeats]; for (int i = 0; i < kFeats; i++) f[i] = (uint8_t)((k.key >> (4 * i)) & 0xF);
            const Tune t3 = one(kAggr, 3); TuneCtx c; c.dband = f[fD] == 0 ? 0 : f[fD] == 1 ? 2 : 4; c.opp_cls = f[fO]; double w[16]; const double s = entry_weights(&t3, nullptr, lab, lab, k, 1.0f, c, w);
            for (unsigned j = 0; j < k.n; j++) { const int a = lab.choi[k.first + j].action; if (a == aLight1 || a == aLight3 || a == aHeavy || a == aSpecial || a == aJumpAtk) pa += w[j] / s; } wsum += 1; }
        const Tune t3 = one(kAggr, 3);
        const Meas m3 = fights(lab, nullptr, &t3, nullptr, 4, fo);
        std::printf("Aggression +3 attack share: predicted %.1f%%, played %.1f%%\n", 100 * pa / wsum, 100 * share_of(m3, kAtk));
        CHECK(std::fabs(pa / wsum - share_of(m3, kAtk)) < 0.05);
    }

    // ---- 7. preview = policy: the shared weights give the policy's own pick weight at every decision ----
    {
        FightOpt fp = fo; fp.parity = true;
        Tune t = steps(2, 1, 0, 2, 0, 1, -1); t.fam = { rule(family_id(lab.act[aHeavy]), kUseFav2, 150, 200), rule(family_id(lab.act[aCircle]), kUseNever) }; tune_clamp(&t);
        const Meas m = fights(lab, nullptr, &t, nullptr, 4, fp), m1 = fights(lab, nullptr, &t, nullptr, 1, fp);
        std::printf("preview = policy: %u + %u decisions, largest weight difference %.2e\n", m.parity_n, m1.parity_n, std::max(m.max_parity_err, m1.max_parity_err));
        CHECK(m.parity_n > 2000 && m.max_parity_err < 1e-12 && m1.max_parity_err < 1e-12);
    }

    // ---- 8. the drill filter: answers only in the situation, holds outside it; one family only ----
    {
        Filter fl; fl.on = true; fl.d3 = 0; fl.opp_cls = kOppAttacking;
        Policy p; p.reset(&lab, &labh, 4, 6); p.set_filter(&fl);
        ScenRng r{ 5 }; Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 400000; me.act = op.act = 0; static const float dists[3] = { 1.5f, 7, 20 }; int band = 0;
        uint32_t inside = 0, holds = 0, wrong = 0, cpu = 0;
        for (int t = 0; t < 20000; t++) {
            if (t % 90 == 0) band = (int)(r.next() % 3);
            if (t % 60 == 0) op.act = (int32_t)(r.next() % 7);
            op.z = dists[band];
            Trace tr{}; bool dec = false; const Out o = p.tick(me, op, 0, &tr, &dec); cpu += o.cpu;
            if (!dec) continue;
            if (tr.src == kSrcHold) { holds++; continue; }
            inside++;
            const int d3v = (int)(tr.key & 0xF), oc = (int)((tr.key >> (4 * fO)) & 0xF);
            if (d3v != 0 || !(oc == kLight || oc == kHeavy || oc == kSpecial)) wrong++;
        }
        CHECK(inside > 100 && holds > inside && wrong == 0 && cpu == 0 && p.rng_state() - 6 == 3ull * p.stats().decisions * kSplitStep);
        Filter ff; ff.on = true; ff.only_family = family_id(lab.act[aGuard]);
        const Meas m = fights(lab, &labh, nullptr, &ff, 4, fo);
        CHECK(m.fams.size() == 1 && *m.fams.begin() == ff.only_family && m.cpu == 0);
        std::printf("drill filter: %u answers in the situation (none outside), %u holds; one-family drill: %u picks, all Guard\n", inside, holds, m.picks);
    }

    // ---- 9. the optional tune / srcs sections (a shared ghost "with my edits") ----
    {
        Tune t = steps(2, -1, 1, 0, -2, 1, 1); t.fam = { rule(family_id(g.act[0]), kUseNever), rule(family_id(g.act[g.act.size() - 1]), kUseFav2, 150, 200) };
        t.lvl[1].react = 3; t.lvl[2].punish = 35; t.lvl[3].temp_x100 = 120; tune_clamp(&t);
        const std::vector<uint8_t> sec = tune_section_bytes(t);
        CHECK(sec.size() == kTuneSecFixed + 8 * t.fam.size());
        const std::vector<uint8_t> d = with_section(good, "tune", sec);
        Ghost x; std::string w; CHECK(load(d.data(), d.size(), &x, &w) && x.edited() && x.skipped.empty()); if (!w.empty()) std::printf("tune load: %s\n", w.c_str());
        Tune back; CHECK(tune_from_section(x, &back) && !tune_from_section(g, &back));
        tune_from_section(x, &back);
        bool same = tune_section_bytes(back) == sec;
        for (const Action& a : g.act) for (int db : { 0, 2, 4 }) for (int o : { 0, 2, 6 }) same = same && tune_weight(back, x, a, db, o, 0, false) == tune_weight(t, g, a, db, o, 0, false);
        CHECK(same);
        Policy pa, pb; pa.reset(&g, nullptr, 4, 3); pa.set_tune(&t); pb.reset(&x, nullptr, 4, 3); pb.set_tune(&back); uint32_t na, nb;
        CHECK(scen_run(pa, 6000, 2, &na) == scen_run(pb, 6000, 2, &nb));
        auto refused = [&](std::vector<uint8_t> s, const char* expect) { const auto dd = with_section(good, "tune", s); Ghost y; std::string ww;
            const bool ok = load(dd.data(), dd.size(), &y, &ww); if (ok || ww.find(expect) == std::string::npos) std::printf("  expected '%s', got %s '%s'\n", expect, ok ? "loaded" : "refused", ww.c_str());
            return !ok && ww.find(expect) != std::string::npos; };
        { auto s = sec; s[0] = 2; CHECK(refused(s, "tune header")); }
        { auto s = sec; s[4] = 9; CHECK(refused(s, "tune step")); }
        { auto s = sec; s[11] = 1; CHECK(refused(s, "tune step")); }
        { auto s = sec; float f = 9; std::memcpy(&s[12], &f, 4); CHECK(refused(s, "tune value")); }
        { auto s = sec; s[144] = 99; CHECK(refused(s, "tune value")); }
        { auto s = sec; s[170] = 100; CHECK(refused(s, "tune level")); }
        { auto s = sec; s.resize(s.size() - 1); CHECK(refused(s, "section size tune")); }
        if (t.fam.size() >= 2) { auto s = sec; std::swap_ranges(s.begin() + 186, s.begin() + 194, s.begin() + 194); CHECK(refused(s, "tune family order")); }
        { auto s = sec; s[186 + 4] = 7; CHECK(refused(s, "tune family")); }
        // srcs: 44 bytes, version 1
        std::vector<uint8_t> sr; put16v(sr, 1); put16v(sr, 31); put16v(sr, 4); sr.push_back(1); sr.push_back(9); sr.push_back(80); sr.push_back(0); for (int i = 0; i < 32; i++) sr.push_back((uint8_t)i);
        { const auto dd = with_section(good, "srcs", sr); Ghost y; CHECK(load(dd.data(), dd.size(), &y, &w) && y.srcs.on && y.srcs.included == 31 && y.srcs.half_life10 == 9 && y.srcs.sha[5] == 5 && !y.edited()); }
        { auto s = sr; s[6] = 3; const auto dd = with_section(good, "srcs", s); Ghost y; CHECK(!load(dd.data(), dd.size(), &y, &w) && w.find("srcs") != std::string::npos); }
        { auto s = sr; s.push_back(0); const auto dd = with_section(good, "srcs", s); Ghost y; CHECK(!load(dd.data(), dd.size(), &y, &w) && w.find("srcs") != std::string::npos); }
        std::printf("tune section: %zu bytes, round trip same weights and stream; 9 corruptions refused; srcs ok\n", sec.size());
        CHECK(tune_summary(t).find("aggr +2") != std::string::npos && tune_summary(steps(0)) == "like you" && tune_summary(Tune()) == "off");
    }

    // ---- 10. the invariants on the synth ghost and any real ghosts given ----
    any_ghost(g, "synth");
    for (int i = 3; i < argc; i++) {
        const std::vector<uint8_t> d = slurp(argv[i]); Ghost x; std::string w;
        if (!load(d.data(), d.size(), &x, &w)) { std::printf("%s: not loaded (%s), skipped\n", argv[i], w.c_str()); continue; }
        if (!std::memcmp(x.sha, kHouse39v4Sha8, 8)) golden(x, kHouse39Gold, sizeof kHouse39Gold / sizeof kHouse39Gold[0], "house_39_v4");
        any_ghost(x, argv[i]);
    }
    std::printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
