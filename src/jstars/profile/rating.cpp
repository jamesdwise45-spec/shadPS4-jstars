// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// rating.cpp -- see rating.h.

#include "rating.h"
#include "profile_store.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

namespace JStars::Profile::Ranked {

namespace fs = std::filesystem;
using json = nlohmann::json;

static constexpr double kPi = 3.14159265358979323846;
static const double kQ = std::log(10.0) / 400.0;

double G(double rd) { return 1.0 / std::sqrt(1.0 + 3.0 * kQ * kQ * rd * rd / (kPi * kPi)); }

double Expected(double r, double rj, double rdj) { return 1.0 / (1.0 + std::pow(10.0, -G(rdj) * (r - rj) / 400.0)); }

Rating Update(const Rating& me, const std::vector<Opponent>& games, const Constants& k, bool clamp)
{
    double v_inv = 0.0, delta_sum = 0.0;
    for (const auto& o : games) {
        const double w = std::clamp(o.weight, 0.0, 1.0);
        if (w <= 0.0) continue;
        const double g = G(o.rd);
        const double e = Expected(me.r, o.r, o.rd);
        v_inv += w * kQ * kQ * g * g * e * (1.0 - e);
        delta_sum += w * g * (o.score - e);
    }
    if (v_inv <= 0.0) return me;   // no game with weight: nothing moves
    const double d2 = 1.0 / v_inv;
    const double denom = 1.0 / (me.rd * me.rd) + 1.0 / d2;
    Rating out = me;
    out.r = me.r + kQ / denom * delta_sum;
    out.rd = std::sqrt(1.0 / denom);
    if (clamp) {
        out.rd = std::clamp(out.rd, k.rd_min, k.rd_max);
        out.r = std::max(out.r, k.floor);
    }
    return out;
}

double RdAfterIdle(double rd, double days, const Constants& k)
{
    if (days <= 0) return rd;
    return std::min(std::sqrt(rd * rd + k.c_per_day * k.c_per_day * days), k.rd_max);
}

Rating Age(const Rating& me, int64_t now, const Constants& k)
{
    Rating out = me;
    if (me.last > 0 && now > me.last) out.rd = RdAfterIdle(me.rd, (double)(now - me.last) / 86400.0, k);
    return out;
}

std::pair<double, double> Preview(const Rating& me, const Opponent& opp, int64_t now, const Constants& k)
{
    const Rating aged = Age(me, now, k);
    Opponent w = opp, l = opp;
    w.score = 1.0;
    l.score = 0.0;
    return {Update(aged, {w}, k).r - aged.r, Update(aged, {l}, k).r - aged.r};
}

double RepeatPairWeight(int nth)
{
    if (nth <= 3) return 1.0;
    if (nth <= 7) return 0.5;
    return 0.0;
}

bool IsProvisional(const Rating& me, const Constants& k) { return me.games < k.placement_matches || me.rd > k.provisional_rd; }

// ---- tiers -----------------------------------------------------------------------------------------------------------------------------
const char* TierName(Tier t)
{
    static const char* const names[] = {"Tryout",     "Newcomer",   "One-Shot",  "Serial",      "Color Page",
                                        "Lead Story", "Cover Star", "Legend",    "Victory Star"};
    return (size_t)t < std::size(names) ? names[(size_t)t] : "";
}

static bool Divided(Tier t) { return t >= Tier::OneShot && t <= Tier::CoverStar; }

int Step::Index() const
{
    switch (tier) {
    case Tier::Tryout: return 0;
    case Tier::Newcomer: return 1;
    case Tier::Legend: return 17;
    case Tier::VictoryStar: return 18;
    default: return 2 + ((int)tier - (int)Tier::OneShot) * 3 + (3 - std::clamp(division, 1, 3));
    }
}

Step Step::FromIndex(int i)
{
    i = std::clamp(i, 0, kStepCount - 1);
    if (i == 0) return {Tier::Tryout, 0};
    if (i == 1) return {Tier::Newcomer, 0};
    if (i == 17) return {Tier::Legend, 0};
    if (i == 18) return {Tier::VictoryStar, 0};
    return {(Tier)((int)Tier::OneShot + (i - 2) / 3), 3 - (i - 2) % 3};
}

int BadgeId(const Step& s)
{
    switch (s.tier) {
    case Tier::Tryout: return 21;      // G
    case Tier::Newcomer: return 20;    // F3
    case Tier::Legend: return 2;       // S3
    case Tier::VictoryStar: return 0;  // S1
    default: {
        // One-Shot E (15..17), Serial D (12..14), Color Page C (9..11), Lead Story B (6..8), Cover Star A (3..5)
        const int base = 15 - ((int)s.tier - (int)Tier::OneShot) * 3;
        return base + std::clamp(s.division, 1, 3) - 1;
    }
    }
}

std::string BadgeTexture(const Step& s)
{
    char buf[32];
    std::snprintf(buf, sizeof buf, "online_rank_tx_%03d", BadgeId(s));
    return buf;
}

double StepFloor(const Step& s)
{
    switch (s.tier) {
    case Tier::Tryout:
    case Tier::Newcomer: return -std::numeric_limits<double>::infinity();
    case Tier::Legend:
    case Tier::VictoryStar: return 1650.0;
    default: return 900.0 + ((int)s.tier - (int)Tier::OneShot) * 150.0 + (3 - std::clamp(s.division, 1, 3)) * 50.0;
    }
}

Step RawStep(double r, bool top25_active)
{
    if (r >= 1650.0) return {top25_active ? Tier::VictoryStar : Tier::Legend, 0};
    if (r < 900.0) return {Tier::Newcomer, 0};
    const int band = std::min(4, (int)((r - 900.0) / 150.0));
    const int within = std::min(2, (int)((r - 900.0 - band * 150.0) / 50.0));
    return {(Tier)((int)Tier::OneShot + band), 3 - within};
}

Display Advance(const Display& d, const Rating& r, bool top25_active, const Constants& k)
{
    Display out = d;
    if (IsProvisional(r, k)) {   // "?" again (placement, or a long break): the next established step starts fresh
        out.shown = -1;
        out.protect = 0;
        return out;
    }
    const int raw = RawStep(r.r, top25_active).Index();
    bool promoted = false;
    if (out.shown < 0) {
        out.shown = raw;
    } else {
        if (Step::FromIndex(out.shown).tier == Tier::VictoryStar && !top25_active) out.shown = Step{Tier::Legend, 0}.Index();
        if (raw > out.shown) {
            promoted = Step::FromIndex(raw).tier != Step::FromIndex(out.shown).tier;
            out.shown = raw;
            if (promoted) out.protect = k.promotion_protect;
        } else if (raw < out.shown) {
            if (out.protect <= 0 && r.r < StepFloor(Step::FromIndex(out.shown)) - k.demotion_buffer) out.shown = raw;
        }
    }
    if (!promoted && out.protect > 0) --out.protect;
    out.peak = std::max(out.peak, out.shown);
    return out;
}

static std::string RomanDivision(int d) { return d == 3 ? "III" : d == 2 ? "II" : "I"; }

View ViewOf(const Rating& r, const Display& d, bool top25_active, const Constants& k)
{
    View v;
    v.rating = (int)std::lround(r.r);
    if (r.games <= 0) {
        v.provisional = true;
        v.label = "Unranked";
        return v;
    }
    if (IsProvisional(r, k)) {
        v.provisional = true;
        v.step = {Tier::Tryout, 0};
        v.badge = BadgeId(v.step);
        v.label = r.games <= k.placement_matches
                      ? "Tryout " + std::to_string(std::min(r.games, k.placement_matches)) + "/" + std::to_string(k.placement_matches)
                      : "?";
        return v;
    }
    v.step = d.shown >= 0 ? Step::FromIndex(d.shown) : RawStep(r.r, top25_active);
    v.badge = BadgeId(v.step);
    v.label = TierName(v.step.tier);
    if (Divided(v.step.tier)) v.label += " " + RomanDivision(v.step.division);
    return v;
}

// ---- persistence -----------------------------------------------------------------------------------------------------------------------
Book::Book(fs::path profile_dir) : dir_(std::move(profile_dir)) {}

bool Book::Load()
{
    modes_.clear();
    read_only_ = false;
    std::ifstream in(dir_ / kRatingFile, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    json j = json::parse(ss.str(), nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("v") || !j["v"].is_number_integer()) return false;
    if (j["v"].get<int>() > kFileVersion) read_only_ = true;
    if (!j.contains("modes") || !j["modes"].is_object()) return false;
    try {
        for (auto it = j["modes"].begin(); it != j["modes"].end(); ++it) {
            const json& m = it.value();
            ModeEntry e;
            e.rating.r = m.at("r").get<double>();
            e.rating.rd = m.at("rd").get<double>();
            e.rating.last = m.value("last", (int64_t)0);
            e.rating.games = m.value("games", 0);
            e.display.shown = m.value("shown", -1);
            e.display.protect = m.value("protect", 0);
            e.display.peak = m.value("peak", -1);
            if (!std::isfinite(e.rating.r) || !std::isfinite(e.rating.rd) || e.rating.rd <= 0 || e.rating.games < 0) continue;
            modes_[it.key()] = e;
        }
    } catch (const json::exception&) {
        modes_.clear();
        return false;
    }
    return true;
}

bool Book::Save() const
{
    if (read_only_) return false;
    json j;
    j["v"] = kFileVersion;
    json modes = json::object();
    for (const auto& [name, e] : modes_) {
        modes[name] = {{"r", e.rating.r},           {"rd", e.rating.rd},           {"last", e.rating.last},
                       {"games", e.rating.games},   {"shown", e.display.shown},    {"protect", e.display.protect},
                       {"peak", e.display.peak}};
    }
    j["modes"] = std::move(modes);
    std::error_code ec;
    fs::create_directories(dir_, ec);
    return WriteFileAtomic(dir_ / kRatingFile, j.dump(2) + "\n");
}

const ModeEntry* Book::Get(std::string_view mode) const
{
    auto it = modes_.find(std::string(mode));
    return it == modes_.end() ? nullptr : &it->second;
}

ModeEntry Book::Entry(std::string_view mode) const
{
    if (const ModeEntry* e = Get(mode)) return *e;
    return ModeEntry{};
}

bool Book::Apply(std::string_view mode, const Opponent& opp, int64_t now, bool top25_active, const Constants& k)
{
    if (read_only_) return false;
    ModeEntry e = Entry(mode);
    if (e.rating.games == 0 && e.rating.last == 0) e.rating = Rating{k.start, k.start_rd, 0, 0};
    Rating r = Update(Age(e.rating, now, k), {opp}, k);
    r.last = now;
    r.games = e.rating.games + 1;
    ModeEntry next{r, Advance(e.display, r, top25_active, k)};
    const auto key = std::string(mode);
    const auto old = modes_;
    modes_[key] = next;
    if (!Save()) {
        modes_ = old;
        return false;
    }
    return true;
}

bool Book::Set(std::string_view mode, const Rating& r, bool top25_active, const Constants& k)
{
    if (read_only_) return false;
    ModeEntry e = Entry(mode);
    ModeEntry next{r, r.games > e.rating.games ? Advance(e.display, r, top25_active, k) : e.display};
    const auto old = modes_;
    modes_[std::string(mode)] = next;
    if (!Save()) {
        modes_ = old;
        return false;
    }
    return true;
}

} // namespace JStars::Profile::Ranked
