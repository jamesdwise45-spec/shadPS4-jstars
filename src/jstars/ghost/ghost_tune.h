// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// ghost_tune.h -- ENHANCEMENT (opt-in, off until the player edits): ghost creative control, the "ghost brain controls" (lane 2 of
// research/GHOST_CREATIVE_CONTROL_DESIGN.md, sections 3, 4, 9 and L.2). Pure: no game or runtime calls, host-tested by
// tools/ghost/ghost_tune_test.cpp and ghost_core_test.cpp.
//
// The rule behind every control: an edit only REWEIGHTS the ghost's own choices in a situation. It never adds a move or a key. Each pick
// weight of ghost_core.h's Policy (count^(1/temp) x punish memory x STYL x n-gram) is multiplied by tune_weight(), which is clamped
// to 0.25..4 (0 for a banned family); the temperature never goes under 0.8 (or the file's own, when that is lower), the reaction delay
// never under 6 ticks (or the drawn one, when that is lower), and banned families cover at most 30 % of the ghost's decisions.
// A null (or "off") Tune is today's ghost, bit for bit, and a decision still makes exactly three draws.
//
// Include order: this header and ghost_core.h include each other at the right point (the core's Policy needs Tune; Tune needs the
// core's Action / Ghost). Including either one first works.
#if !defined(JSTARS_GHOST_CORE_TYPES)
#include "ghost_core.h"   // defines the types, then includes this file again at the point the Policy needs it
#elif !defined(JSTARS_GHOST_TUNE_BODY)
#define JSTARS_GHOST_TUNE_BODY
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace jgh {

// ---- the frozen interface (design L.2) ----------------------------------------------------------------------------------------------
// Slider steps are -3..+3; one step is x1.4 (+3 about x2.7, -3 about x0.36). Range: + = Rushdown (closer), - = Zoner (design L.5).
enum Slider : int { kAggr = 0, kDef, kCmbCont, kCmbLen, kVar, kRisk, kRange, kSliders };
enum Use : uint8_t { kUseNormal = 0, kUseLess, kUseFav15, kUseFav2, kUseFav3, kUseNever };
struct FamilyRule { uint32_t family; uint8_t use = kUseNormal, opener = 100, punish = 100; };   // x100 multipliers (100 = off)
struct LevelOverride { int8_t react = 0; uint8_t punish = 0xFF; uint16_t temp_x100 = 0; };    // 0xFF / 0 = the file's value
struct Tune {
    bool on = false;
    int8_t step[kSliders] = {};
    float cls_band[3][8] = { { 1, 1, 1, 1, 1, 1, 1, 1 }, { 1, 1, 1, 1, 1, 1, 1, 1 }, { 1, 1, 1, 1, 1, 1, 1, 1 } };   // [close, mid, far][class]
    float dir_band[3][3] = { { 1, 1, 1 }, { 1, 1, 1 }, { 1, 1, 1 } };                                                // [band][toward, side, away]
    float guard_when_attacked = 1, presses3 = 1, single = 1, close_heavy = 1;
    float ngram_beta = 2.0f; int ngram_window = 12;
    int no_repeat = 0; float repeat_close = 0.6f;   // no_repeat 0 = the Policy's own set_no_repeat value
    float temp_mul = 1; int8_t punish_shift = 0;    // punish_shift: added to the level's punish factor x100 (0 = off stays off)
    LevelOverride lvl[4];
    std::vector<FamilyRule> fam;   // sorted by family
};
// Drills (design 6, 4.2): the ghost answers only in this situation, and holds (stands still) outside it.
//   d3: 0 close, 1 mid, 2 far, 0xF any. opp_cls: the player's state class (jgh::Cls 0..7), kOppAttacking (8) = any attack
//   (Light / Heavy / Special), 0xF any. only_family: 0 = all, else only this family's choices.
struct Filter { bool on = false; uint8_t d3 = 0xF, opp_cls = 0xF; uint32_t only_family = 0; };
inline constexpr uint8_t kOppAttacking = 8;

// ---- guardrails (design 9.1, 9.2) ----
inline constexpr double kStepMul = 1.4, kMulLo = 0.25, kMulHi = 4.0;
inline constexpr float kTempFloor = 0.8f;
inline constexpr int kDelayFloor = 6;
inline constexpr double kBanCap = 0.30;          // banned families: at most 30 % of the decisions
inline constexpr double kStillYouFloor = 0.60;   // the sliders stop here ("Your ghost would stop playing like you")
inline constexpr double kStillYouPublish = 0.75, kCpuFillWarn = 0.10;

inline double step_mul(int step) { return std::pow(kStepMul, (double)step); }
inline double clampd(double v, double lo, double hi) { return v != v ? lo : v < lo ? lo : v > hi ? hi : v; }
inline float clamp_mul(float v) { return (v != v) ? 1.0f : v < (float)kMulLo ? (float)kMulLo : v > (float)kMulHi ? (float)kMulHi : v; }

// ---- what an action is (the same rules as the pause menu's main_dir / describe, so a family reads as its reply words) ----------------
// buttons: DIGITAL2 << 8 | DIGITAL1 (the default layout: the builder maps recorded words back to it, so the ids are keymap-proof)
inline constexpr uint16_t kAtkBtns = 0x8000u | 0x1000u | 0x2000u | 0x4000u;   // Square Triangle Circle Cross
inline constexpr uint16_t kStrikeBtns = 0x8000u | 0x1000u | 0x2000u;           // Square Triangle Circle (an attack in the air)
inline constexpr uint16_t kModBtns2 = 0x0800u | 0x0400u | 0x0100u | 0x0200u;   // R1 L1 L2 R2
struct ActInfo { uint8_t cls = 0, dir = 0, dirg = 0; int presses = 0; uint16_t first = 0, mod = 0; bool strike = false; };
// dir group: 0 none, 1 toward (1, 2, 8), 2 side (3, 7), 3 away (4, 5, 6)
inline uint8_t dir_group(uint8_t d) { return d == 0 ? 0 : (d == 1 || d == 2 || d == 8) ? 1 : (d == 3 || d == 7) ? 2 : 3; }
inline ActInfo act_info(const Action& a)
{
    ActInfo r; r.cls = a.cls;
    int best = 0; uint16_t prev = 0;
    for (int i = 0; i < a.steps && i < kMaxSteps; i++) {
        const Step& s = a.s[i];
        if (s.dir && s.ticks > best) { best = s.ticks; r.dir = s.dir; }   // main_dir: the step held longest
        const uint16_t b = s.buttons, edge = (uint16_t)((b & kAtkBtns) & ~(prev & kAtkBtns));
        if (edge) { if (!r.presses) r.first = edge; r.presses++; }
        if ((b & kAtkBtns) && !r.mod) r.mod = (uint16_t)(b & kModBtns2);   // describe: the first modifier held with an attack button
        if (b & kStrikeBtns) r.strike = true;
        prev = b;
    }
    r.dirg = dir_group(r.dir);
    return r;
}
inline bool is_attack_cls(int c) { return c == kLight || c == kHeavy || c == kSpecial; }
// an attack chunk: Light / Heavy / Special, or a jump with Square / Triangle / Circle in it
inline bool is_attack(const ActInfo& i) { return is_attack_cls(i.cls) || (i.cls == kAir && i.strike); }

// ---- move families (design 4.1): a stable id across rebuilds (ACTN indices change; families do not) --------------------------------
// family = FNV-1a 32 over 10 bytes: 'J' 'F' '1', class, first attack press (u16 LE: the attack buttons newly pressed at the first press
// edge), modifier (u16 LE: the first R1 / L1 / L2 / R2 held with an attack button), main direction group (0 none, 1 toward, 2 side,
// 3 away), press bucket (0, 1, 2, 3 = 3 or more). ghost_build.py computes the same (lane 3; the rule and vectors are in
// ghost_key_vectors.csv "F," rows and the reference in ghost_tune_test.sh). Never 0 (0 means "no family" in Filter).
inline uint32_t family_of(const ActInfo& i)
{
    const uint8_t b[10] = { 'J', 'F', '1', i.cls, (uint8_t)(i.first & 0xFF), (uint8_t)(i.first >> 8), (uint8_t)(i.mod & 0xFF), (uint8_t)(i.mod >> 8),
                            i.dirg, (uint8_t)(i.presses >= 3 ? 3 : i.presses) };
    uint32_t h = 2166136261u;
    for (uint8_t c : b) { h ^= c; h *= 16777619u; }
    return h ? h : 1u;
}
inline uint32_t family_id(const Action& a) { return family_of(act_info(a)); }

inline const FamilyRule* find_rule(const Tune& t, uint32_t family)
{
    auto it = std::lower_bound(t.fam.begin(), t.fam.end(), family, [](const FamilyRule& r, uint32_t f) { return r.family < f; });
    return (it != t.fam.end() && it->family == family) ? &*it : nullptr;
}
inline double use_mul(uint8_t u) { return u == kUseLess ? 0.5 : u == kUseFav15 ? 1.5 : u == kUseFav2 ? 2.0 : u == kUseFav3 ? 3.0 : u == kUseNever ? 0.0 : 1.0; }

// ---- the weight (design 3, 4.2). One shared function: the Policy, the preview and likeness() all call it. ---------------------------
// dband: the D feature (0..5, kU unknown); opp_cls: the player's state class as the ghost sees it (O feature); prev_cls: the class of the
// ghost's previous chunk (-1 / kU none); opp_whiffed: the player's attack ended in the last 20 ticks without hurting the ghost.
// Returns 1 for an off tune; else 0 (banned) or a value in 0.25..4.
inline double tune_weight(const Tune& t, const Ghost& g, const Action& a, int dband, int opp_cls, int prev_cls, bool opp_whiffed)
{
    (void)g;
    if (!t.on) return 1.0;
    const ActInfo i = act_info(a);
    const FamilyRule* fr = t.fam.empty() ? nullptr : find_rule(t, family_of(i));
    if (fr && fr->use == kUseNever) return 0.0;
    const int b3 = (dband >= 0 && dband <= 5) ? (dband <= 1 ? 0 : dband <= 3 ? 1 : 2) : -1;
    const bool atk = is_attack(i), moving = i.cls == kNeutral || i.cls == kMove || (i.cls == kAir && !i.strike);
    double m = 1.0;
    if (b3 >= 0) {
        if (i.cls < 8 && !(i.cls == kAir && !i.strike)) m *= t.cls_band[b3][i.cls];   // a jump without an attack is movement
        if (moving && i.dirg) m *= t.dir_band[b3][i.dirg - 1];
        if (b3 == 0 && (i.cls == kHeavy || i.cls == kSpecial)) m *= t.close_heavy;
    }
    if (is_attack_cls(opp_cls)) {   // Defence: only while the player is attacking
        if (i.cls == kGuard) m *= t.guard_when_attacked;
        else if (moving && i.dirg == 3) m *= std::sqrt((double)t.guard_when_attacked);
    }
    if (is_attack_cls(i.cls)) { if (i.presses >= 3) m *= t.presses3; else if (i.presses == 1) m *= t.single; }
    if (fr) {
        m *= use_mul(fr->use);
        const bool opener_ctx = prev_cls < 0 || prev_cls == kNeutral || prev_cls == kMove || prev_cls == kGuard || prev_cls == kU;
        if (atk && opener_ctx && fr->opener > 100) m *= fr->opener / 100.0;
        if (atk && opp_whiffed && dband >= 0 && dband <= 2 && fr->punish > 100) m *= fr->punish / 100.0;
    }
    return clampd(m, kMulLo, kMulHi);
}

// ---- the sliders -> the multipliers (what jgp::compile calls; design 3) -------------------------------------------------------------
// Resets every derived field to "no change", then applies step[]. Keeps fam and lvl. Sets on.
inline void tune_from_steps(Tune* t)
{
    for (auto& r : t->cls_band) for (float& v : r) v = 1;
    for (auto& r : t->dir_band) for (float& v : r) v = 1;
    t->guard_when_attacked = t->presses3 = t->single = t->close_heavy = 1;
    t->ngram_beta = 2.0f; t->ngram_window = 12; t->no_repeat = 0; t->repeat_close = 0.6f; t->temp_mul = 1; t->punish_shift = 0;
    for (int i = 0; i < kSliders; i++) t->step[i] = (int8_t)(t->step[i] < -3 ? -3 : t->step[i] > 3 ? 3 : t->step[i]);
    auto mulf = [](float& v, double m) { v = (float)(v * m); };
    {   // Aggression: attacks x m, waiting x 1/m, moving away x 1/m, moving in x sqrt(m)
        const double m = step_mul(t->step[kAggr]);
        for (int b = 0; b < 3; b++) {
            mulf(t->cls_band[b][kLight], m); mulf(t->cls_band[b][kHeavy], m); mulf(t->cls_band[b][kSpecial], m); mulf(t->cls_band[b][kAir], m);
            mulf(t->cls_band[b][kNeutral], 1 / m); mulf(t->dir_band[b][2], 1 / m); mulf(t->dir_band[b][0], std::sqrt(m));
        }
    }
    t->guard_when_attacked = (float)step_mul(t->step[kDef]);   // Defence: guard x m while attacked (backing off x sqrt(m))
    {   // Combo continuation: the n-gram beta 0..4; from +2 the hit window grows to 18 ticks
        const int s = t->step[kCmbCont];
        t->ngram_beta = (float)clampd(2.0 + s * 0.66, 0.0, 4.0); t->ngram_window = s >= 2 ? 18 : 12;
    }
    {   // Combo length: 3+ presses x m, single presses x 1/sqrt(m)
        const double m = step_mul(t->step[kCmbLen]);
        t->presses3 = (float)m; t->single = (float)(1 / std::sqrt(m));
    }
    {   // Variety: + no-repeat limit 4 / 3 / 2 with the close value 0.6 / 0.5 / 0.4; - temperature x0.9 per step (floor at run time)
        const int s = t->step[kVar];
        if (s > 0) { static const int lim[3] = { 4, 3, 2 }; static const float cl[3] = { 0.6f, 0.5f, 0.4f }; t->no_repeat = lim[s - 1]; t->repeat_close = cl[s - 1]; }
        if (s < 0) t->temp_mul = (float)(t->temp_mul * std::pow(0.9, -s));
    }
    {   // Risk: Bold = temperature +10 % per step, punish learning less strict (+0.1 per step, 0.5 -> 0.8), Heavy / Special up close x m;
        // Safe = the reverse (punish stricter -0.05 per step, 0.5 -> 0.35)
        const int s = t->step[kRisk];
        t->temp_mul = (float)(t->temp_mul * (1.0 + 0.1 * s));
        t->punish_shift = (int8_t)(s > 0 ? 10 * s : 5 * s);
        t->close_heavy = (float)step_mul(s);
    }
    {   // Range: + Rushdown: moving in at mid and far x m, attacks up close x m; - Zoner: Special far x m, away / around far x m, away close x m
        const int s = t->step[kRange];
        if (s > 0) {
            const double m = step_mul(s);
            mulf(t->dir_band[1][0], m); mulf(t->dir_band[2][0], m);
            mulf(t->cls_band[0][kLight], m); mulf(t->cls_band[0][kHeavy], m); mulf(t->cls_band[0][kSpecial], m); mulf(t->cls_band[0][kAir], m);
        } else if (s < 0) {
            const double m = step_mul(-s);
            mulf(t->cls_band[2][kSpecial], m); mulf(t->dir_band[2][2], m); mulf(t->dir_band[2][1], m); mulf(t->dir_band[0][2], m);
        }
    }
    t->on = true;
}

// ---- the clamps (design 9.1) ----
// Every multiplier 0.25..4 (NaN = 1), steps -3..3, beta 0..4, window 1..31, no-repeat 0 or 2..9, close 0.1..1, temp_mul 0.25..4, level
// overrides in range (react -3..6, punish 0..100 or 0xFF, temperature 0 or 0.8..10), family rules sorted, unique, in range.
inline void tune_clamp(Tune* t)
{
    for (auto& r : t->cls_band) for (float& v : r) v = clamp_mul(v);
    for (auto& r : t->dir_band) for (float& v : r) v = clamp_mul(v);
    t->guard_when_attacked = clamp_mul(t->guard_when_attacked); t->presses3 = clamp_mul(t->presses3); t->single = clamp_mul(t->single);
    t->close_heavy = clamp_mul(t->close_heavy); t->temp_mul = clamp_mul(t->temp_mul);
    for (int i = 0; i < kSliders; i++) t->step[i] = (int8_t)(t->step[i] < -3 ? -3 : t->step[i] > 3 ? 3 : t->step[i]);
    t->ngram_beta = (float)clampd(t->ngram_beta, 0.0, 4.0);
    t->ngram_window = t->ngram_window < 1 ? 1 : t->ngram_window > 31 ? 31 : t->ngram_window;
    t->no_repeat = t->no_repeat <= 0 ? 0 : t->no_repeat < 2 ? 2 : t->no_repeat > 9 ? 9 : t->no_repeat;
    t->repeat_close = (float)clampd(t->repeat_close, 0.1, 1.0);
    t->punish_shift = (int8_t)(t->punish_shift < -50 ? -50 : t->punish_shift > 50 ? 50 : t->punish_shift);
    for (LevelOverride& l : t->lvl) {
        l.react = (int8_t)(l.react < -3 ? -3 : l.react > 6 ? 6 : l.react);
        if (l.punish != 0xFF && l.punish > 100) l.punish = 100;
        if (l.temp_x100 && l.temp_x100 < 80) l.temp_x100 = 80;
        if (l.temp_x100 > 1000) l.temp_x100 = 1000;
    }
    std::stable_sort(t->fam.begin(), t->fam.end(), [](const FamilyRule& a, const FamilyRule& b) { return a.family < b.family; });
    std::vector<FamilyRule> u;
    for (const FamilyRule& r : t->fam) {   // one rule per family (the last one given wins); drop no-op rules
        FamilyRule x = r;
        if (x.use > kUseNever) x.use = kUseNormal;
        x.opener = x.opener < 100 ? 100 : x.opener > 200 ? 200 : x.opener;
        x.punish = x.punish < 100 ? 100 : x.punish > 200 ? 200 : x.punish;
        if (!u.empty() && u.back().family == x.family) u.back() = x; else u.push_back(x);
    }
    u.erase(std::remove_if(u.begin(), u.end(), [](const FamilyRule& r) { return r.use == kUseNormal && r.opener == 100 && r.punish == 100; }), u.end());
    t->fam = std::move(u);
}

// The finest ladder level the file has (every level counts the same samples: KEY0 unless the builder left it empty)
inline int finest_level(const Ghost& g) { for (int lv = 0; lv < 4; lv++) if (!g.keys[lv].empty()) return lv; return 0; }
// The share of the ghost's decisions whose choice is of `family` (CHOI counts over the finest situations)
inline std::map<uint32_t, double> family_shares(const Ghost& g)
{
    std::map<uint32_t, double> m; double tot = 0;
    std::vector<uint32_t> fid(g.act.size());
    for (size_t i = 0; i < g.act.size(); i++) fid[i] = family_id(g.act[i]);
    for (const KeyEnt& k : g.keys[finest_level(g)]) for (unsigned j = 0; j < k.n; j++) { const Choice& c = g.choi[k.first + j]; m[fid[c.action]] += c.count; tot += c.count; }
    if (tot > 0) for (auto& kv : m) kv.second /= tot;
    return m;
}
inline double ban_share(const Ghost& g, const Tune& t)
{
    const auto sh = family_shares(g); double s = 0;
    for (const FamilyRule& r : t.fam) if (r.use == kUseNever) { auto it = sh.find(r.family); if (it != sh.end()) s += it->second; }
    return s;
}
// The clamps plus the ban cap against this ghost: past 30 %, the rarest bans are lifted first (design L.2). Returns the bans lifted.
inline int tune_clamp(Tune* t, const Ghost& g)
{
    tune_clamp(t);
    const auto sh = family_shares(g);
    std::vector<std::pair<double, size_t>> bans; double s = 0;
    for (size_t i = 0; i < t->fam.size(); i++) if (t->fam[i].use == kUseNever) {
        auto it = sh.find(t->fam[i].family); const double v = it == sh.end() ? 0 : it->second; bans.push_back({ v, i }); s += v; }
    std::stable_sort(bans.begin(), bans.end(), [](const std::pair<double, size_t>& a, const std::pair<double, size_t>& b) { return a.first < b.first; });
    int lifted = 0;
    for (size_t k = 0; k < bans.size() && s > kBanCap + 1e-12; k++) { t->fam[bans[k].second].use = kUseNormal; s -= bans[k].first; lifted++; }
    if (lifted) tune_clamp(t);   // drops the rules that became no-ops
    return lifted;
}

// ---- the level knobs at run time (design 3: Risk, Variety, Reaction speed, Learns from your punishes) ---------------------------------
inline bool tune_on(const Tune* t) { return t && t->on; }
// the pick temperature: the level's (or the override's) x temp_mul, never under min(0.8, the level's own)
inline float tuned_temp(const Tune* t, const Ghost& g, int level)
{
    const int li = level < 1 ? 0 : level > 4 ? 3 : level - 1;
    float base = g.lev[li].temp;
    if (!tune_on(t)) return base;
    if (t->lvl[li].temp_x100) base = t->lvl[li].temp_x100 / 100.0f;
    float x = base * t->temp_mul;
    const float floor = base < kTempFloor ? base : kTempFloor;
    if (x < floor) x = floor;
    if (x > 10.0f) x = 10.0f;
    return x;
}
// the punish factor x100 (0 = off)
inline uint8_t tuned_punish(const Tune* t, const Ghost& g, int level)
{
    const int li = level < 1 ? 0 : level > 4 ? 3 : level - 1;
    int p = g.lev[li].punish;
    if (!tune_on(t)) return (uint8_t)p;
    if (t->lvl[li].punish != 0xFF) p = t->lvl[li].punish;
    if (p && t->punish_shift) { p += t->punish_shift; p = p < 10 ? 10 : p > 100 ? 100 : p; }
    return (uint8_t)p;
}
// the reaction delay: drawn d plus the level's react override, never under min(d, 6) ticks
inline int tuned_delay(const Tune* t, int level, int d)
{
    if (!tune_on(t)) return d;
    const int li = level < 1 ? 0 : level > 4 ? 3 : level - 1;
    const int r = t->lvl[li].react;
    if (!r) return d;
    int nd = d + r;
    const int floor = d < kDelayFloor ? d : kDelayFloor;
    if (nd < floor) nd = floor;
    return nd > 31 ? 31 : nd;
}

// ---- the drill filter ----
inline bool filter_on(const Filter* f) { return f && f->on; }
inline bool filter_situation(const Filter& f, const uint8_t feat[kFeats])
{
    if (f.d3 != 0xF && d3(feat[fD]) != f.d3) return false;
    if (f.opp_cls == 0xF) return true;
    if (f.opp_cls == kOppAttacking) return is_attack_cls(feat[fO]);
    return feat[fO] == f.opp_cls;
}

// The context of one decision, as the Policy saw it (Policy::last_ctx; the preview passes its own)
struct TuneCtx { int dband = kU, opp_cls = kU, prev_cls = -1; bool whiffed = false; };
// The full multiplier of a choice: the tune's weight and the drill filter's family (1 when both are off)
inline double choice_mul(const Tune* t, const Filter* f, const Ghost& gh, const Action& a, const TuneCtx& c)
{
    double m = tune_on(t) ? tune_weight(*t, gh, a, c.dband, c.opp_cls, c.prev_cls, c.whiffed) : 1.0;
    if (m > 0 && filter_on(f) && f->only_family && family_id(a) != f->only_family) m = 0;
    return m;
}
// The pick weights of one entry without the fight's memory (no punish memory, no n-gram, no anti-repetition): count^(1/temp) x STYL
// class x the tune. What the Policy uses at a decision where those are idle; the preview ("with your edits") and likeness() use it.
// style_owner: the ghost whose STYL applies (the player ghost, also for house answers, as the Policy does). Returns the sum.
inline double entry_weights(const Tune* t, const Filter* f, const Ghost& gh, const Ghost& style_owner, const KeyEnt& e, float temp, const TuneCtx& c, double w[16])
{
    double sum = 0;
    for (unsigned j = 0; j < e.n && j < 16; j++) {
        const Choice& ch = gh.choi[e.first + j];
        double x = std::pow((double)ch.count, 1.0 / temp);
        if (style_owner.style.on) x *= style_owner.style.cls[gh.act[ch.action].cls & 7];
        x *= choice_mul(t, f, gh, gh.act[ch.action], c);
        w[j] = x; sum += x;
    }
    return sum;
}
inline bool entry_any(const Tune* t, const Filter* f, const Ghost& gh, const KeyEnt& e, const TuneCtx& c)
{
    for (unsigned j = 0; j < e.n; j++) if (choice_mul(t, f, gh, gh.act[gh.choi[e.first + j].action], c) > 0) return true;
    return false;
}
// The back-off ladder with the all-zero skip: the first trusted entry with a choice the tune leaves in (nullptr: none)
inline const KeyEnt* tuned_ladder(const Tune* t, const Filter* f, const Ghost& gh, const uint8_t feat[kFeats], const TuneCtx& c, int* level, uint64_t* key, uint32_t* skipped = nullptr)
{
    for (int lv = 0; lv < 4; lv++) {
        const uint64_t k = make_key(lv, feat);
        const KeyEnt* e = gh.find(lv, k);
        if (!e || e->total < gh.band.min_count[lv]) continue;
        if ((tune_on(t) || filter_on(f)) && !entry_any(t, f, gh, *e, c)) { if (skipped) (*skipped)++; continue; }
        *level = lv; *key = k; return e;
    }
    return nullptr;
}

// ---- Still you (design 9.2) ----
// The key-weighted overlap of the plain and the edited pick shares, in expected value (deterministic): every exact situation (KEY0 entry,
// weighted by its samples) goes down the ladder as the Policy would (the edited one with the all-zero skip, then the house ghost, then
// the CPU). A CPU answer is one more "choice": both CPU = overlap; a CPU fallback the edits create = no overlap (cpu_fill counts it).
struct Likeness { double still_you = 1, cpu_fill = 0; uint32_t keys = 0; };
inline Likeness likeness(const Ghost& g, const Ghost* house, const Tune& t, int level)
{
    Likeness L;
    if (house && house->character != g.character) house = nullptr;
    const float tp = tuned_temp(nullptr, g, level), tq = tuned_temp(&t, g, level);
    double W = 0, over = 0, cpu = 0;
    auto shares = [&](const Tune* tt, float temp, const uint8_t f[kFeats], std::map<int, double>* out) {
        TuneCtx c; c.dband = f[fD]; c.opp_cls = f[fO]; c.prev_cls = f[fC] == kU ? -1 : f[fC];
        int lv = -1; uint64_t k = 0; const Ghost* src = &g;
        const KeyEnt* e = tuned_ladder(tt, nullptr, g, f, c, &lv, &k);
        if (!e && house) { e = tuned_ladder(tt, nullptr, *house, f, c, &lv, &k); src = house; }
        if (!e) { (*out)[-1] = 1.0; return; }
        double w[16]; const double s = entry_weights(tt, nullptr, *src, g, *e, temp, c, w);
        for (unsigned j = 0; j < e->n && j < 16; j++) if (w[j] > 0 && s > 0) (*out)[(int)src->choi[e->first + j].action | (src == house ? 0x10000 : 0)] += w[j] / s;
    };
    for (const KeyEnt& k0 : g.keys[finest_level(g)]) {   // every situation of the finest level (KEY0), weighted by its samples
        uint8_t f[kFeats];
        for (int i = 0; i < kFeats; i++) f[i] = (uint8_t)((k0.key >> (4 * i)) & 0xF);
        std::map<int, double> p, q;
        shares(nullptr, tp, f, &p); shares(&t, tq, f, &q);
        double o = 0;
        for (const auto& kv : p) { auto it = q.find(kv.first); if (it != q.end()) o += (std::min)(kv.second, it->second); }
        const double w = k0.total;
        W += w; over += w * (o > 1 ? 1 : o);
        if (q.count(-1)) cpu += w;
        L.keys++;
    }
    if (W > 0) { L.still_you = over / W; L.cpu_fill = cpu / W; }
    if (!tune_on(&t)) { L.still_you = 1; }
    return L;
}

// ---- the optional "tune" section of a shared ghost (design 11.3; the builder writes it, lane 3) -------------------------------------
// Layout, version 1 (little-endian; 186 + 8n bytes):
//   u16 version 1, u16 flags (0), i8 steps[8] (-3..3; [7] = 0), f32 class x band [3][8], f32 direction x band [3][3] (design L.5: per band,
//   as the runtime), u8 ngram beta x 10 (0..40), u8 ngram window (1..31), u8 no-repeat (0, 2..9), u8 close x 100 (10..100),
//   f32 guard_when_attacked, presses3, single, close_heavy, temp_mul (each 0.25..4), i8 punish shift (-50..50), u8 0,
//   per level 4 x {i8 react -3..6, u8 punish 0..100 or 0xFF, u16 temperature x 100 (0 or 80..1000)},
//   then n x {u32 family (strictly increasing), u8 use 0..5, u8 opener 100..200, u8 punish 100..200, u8 0}.
inline constexpr uint32_t kTuneSecFixed = 186;
inline void put16v(std::vector<uint8_t>& v, uint16_t x) { v.push_back((uint8_t)x); v.push_back((uint8_t)(x >> 8)); }
inline void put32v(std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; i++) v.push_back((uint8_t)(x >> (8 * i))); }
inline void putfv(std::vector<uint8_t>& v, float f) { uint32_t u; std::memcpy(&u, &f, 4); put32v(v, u); }
inline std::vector<uint8_t> tune_section_bytes(const Tune& in)
{
    Tune t = in; tune_clamp(&t);
    std::vector<uint8_t> v;
    put16v(v, 1); put16v(v, 0);
    for (int i = 0; i < 8; i++) v.push_back((uint8_t)(i < kSliders ? t.step[i] : 0));
    for (auto& r : t.cls_band) for (float x : r) putfv(v, x);
    for (auto& r : t.dir_band) for (float x : r) putfv(v, x);
    v.push_back((uint8_t)std::lround(t.ngram_beta * 10)); v.push_back((uint8_t)t.ngram_window); v.push_back((uint8_t)t.no_repeat);
    v.push_back((uint8_t)std::lround(t.repeat_close * 100));
    putfv(v, t.guard_when_attacked); putfv(v, t.presses3); putfv(v, t.single); putfv(v, t.close_heavy); putfv(v, t.temp_mul);
    v.push_back((uint8_t)t.punish_shift); v.push_back(0);
    for (const LevelOverride& l : t.lvl) { v.push_back((uint8_t)l.react); v.push_back(l.punish); put16v(v, l.temp_x100); }
    for (const FamilyRule& r : t.fam) { put32v(v, r.family); v.push_back(r.use); v.push_back(r.opener); v.push_back(r.punish); v.push_back(0); }
    return v;
}
// The tune a ghost file carries (its "tune" section), as a Tune; false when it has none
inline bool tune_from_section(const Ghost& g, Tune* out)
{
    if (!g.tune_sec.on) return false;
    const Ghost::TuneSec& s = g.tune_sec;
    Tune t;
    for (int i = 0; i < kSliders; i++) t.step[i] = s.step[i];
    std::memcpy(t.cls_band, s.cls_band, sizeof t.cls_band); std::memcpy(t.dir_band, s.dir_band, sizeof t.dir_band);
    t.ngram_beta = s.beta10 / 10.0f; t.ngram_window = s.window; t.no_repeat = s.no_repeat; t.repeat_close = s.close100 / 100.0f;
    t.guard_when_attacked = s.guard; t.presses3 = s.presses3; t.single = s.single; t.close_heavy = s.close_heavy; t.temp_mul = s.temp_mul;
    t.punish_shift = s.punish_shift;
    for (int i = 0; i < 4; i++) { t.lvl[i].react = s.lvl[i].react; t.lvl[i].punish = s.lvl[i].punish; t.lvl[i].temp_x100 = s.lvl[i].temp100; }
    for (const auto& f : s.fam) { FamilyRule r; r.family = f.family; r.use = f.use; r.opener = f.opener; r.punish = f.punish; t.fam.push_back(r); }
    t.on = true;
    *out = std::move(t);
    return true;
}

// ---- words for the log and the help line ----
inline const char* slider_key(int s)
{
    static const char* k[kSliders] = { "aggr", "def", "cmb_cont", "cmb_len", "var", "risk", "range" };
    return s >= 0 && s < kSliders ? k[s] : "?";
}
inline std::string tune_summary(const Tune& t)
{
    if (!t.on) return "off";
    std::string s;
    for (int i = 0; i < kSliders; i++) if (t.step[i]) { char b[24]; std::snprintf(b, sizeof b, "%s%s %+d", s.empty() ? "" : ", ", slider_key(i), t.step[i]); s += b; }
    int bans = 0, favs = 0; for (const FamilyRule& r : t.fam) { if (r.use == kUseNever) bans++; else if (r.use >= kUseFav15) favs++; }
    if (bans) s += (s.empty() ? "" : ", ") + std::to_string(bans) + (bans == 1 ? " move banned" : " moves banned");
    if (favs) s += (s.empty() ? "" : ", ") + std::to_string(favs) + (favs == 1 ? " move favoured" : " moves favoured");
    return s.empty() ? "like you" : s;
}

}  // namespace jgh
#endif
