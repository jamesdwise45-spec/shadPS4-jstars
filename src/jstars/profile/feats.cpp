// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// feats.cpp -- see feats.h.

#include "feats.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_map>

#include <nlohmann/json.hpp>

namespace JStars::Profile::Feats {

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string FeatEvent(std::string_view feat, int tier) { return "feat:" + std::string(feat) + ":" + std::to_string(tier); }

const Feat* Catalogue::Find(std::string_view id) const
{
    for (const auto& f : feats)
        if (f.id == id) return &f;
    return nullptr;
}

// ---- catalogue loading -----------------------------------------------------------------------------------------------------------------
static const std::pair<const char*, Metric> kMetrics[] = {
    {"count", Metric::Count},           {"distinct", Metric::Distinct},
    {"max_per", Metric::MaxPer},        {"best_streak", Metric::BestStreak},
    {"max_streak_per", Metric::MaxStreakPer}, {"max_distinct_per", Metric::MaxDistinctPer},
    {"sum_hours", Metric::SumHours},    {"best_run_weeks", Metric::BestRunWeeks},
    {"mastery_count", Metric::MasteryCount}, {"feats_reached", Metric::FeatsReached},
};
static const char* const kKeys[] = {"fighter", "partner", "partner_human", "opponent", "stage", "pair",
                                    "support", "build",   "date",          "progress", "mode"};

static bool KnownKey(const std::string& k)
{
    for (const char* x : kKeys)
        if (k == x) return true;
    return false;
}

static bool ParseWhere(const json& j, Where& w, std::string& err)
{
    if (!j.is_object()) { err = "where is not an object"; return false; }
    for (auto it = j.begin(); it != j.end(); ++it) {
        const std::string& k = it.key();
        const json& v = it.value();
        auto boolean = [&](std::optional<bool>& out) {
            if (!v.is_boolean()) return false;
            out = v.get<bool>();
            return true;
        };
        bool ok = true;
        if (k == "mode") {
            const json arr = v.is_array() ? v : json::array({v});
            for (const auto& m : arr) {
                auto mode = m.is_string() ? ModeFromString(m.get<std::string>()) : std::nullopt;
                if (!mode || *mode == Mode::Unknown) { ok = false; break; }
                w.modes.push_back(*mode);
                if (*mode == Mode::Training) w.names_training = true;
            }
        } else if (k == "online") ok = boolean(w.online);
        else if (k == "result") {
            ok = v.is_string();
            if (ok) {
                const auto s = v.get<std::string>();
                if (s == "win") w.result = Result::Win;
                else if (s == "loss") w.result = Result::Loss;
                else if (s == "draw") w.result = Result::Draw;
                else ok = false;
            }
        } else if (k == "end") {
            const json arr = v.is_array() ? v : json::array({v});
            for (const auto& e : arr) {
                const std::string s = e.is_string() ? e.get<std::string>() : "";
                if (s == "ko") w.ends.push_back(EndKind::KO);
                else if (s == "time_up_points") w.ends.push_back(EndKind::TimeUpPoints);
                else if (s == "time_up_health") w.ends.push_back(EndKind::TimeUpHealth);
                else if (s == "forfeit") w.ends.push_back(EndKind::Forfeit);
                else { ok = false; break; }
            }
        } else if (k == "trust") {
            const json arr = v.is_array() ? v : json::array({v});
            for (const auto& e : arr) {
                auto t = e.is_string() ? TrustFromString(e.get<std::string>()) : std::nullopt;
                if (!t) { ok = false; break; }
                w.trusts.push_back(*t);
            }
        } else if (k == "my_points" || k == "their_points") {
            ok = v.is_number_integer() && v.get<int>() >= 0 && v.get<int>() <= 3;
            if (ok) (k == "my_points" ? w.my_points : w.their_points) = v.get<int>();
        } else if (k == "min_fight_s" || k == "max_fight_s") {
            ok = v.is_number() && v.get<double>() >= 0;
            if (ok) (k == "min_fight_s" ? w.min_fight_s : w.max_fight_s) = v.get<double>();
        } else if (k == "after_idle_days") {
            ok = v.is_number_integer() && v.get<int>() > 0;
            if (ok) w.after_idle_days = v.get<int>();
        } else if (k == "partner_human") ok = boolean(w.partner_human);
        else if (k == "four_humans") ok = boolean(w.four_humans);
        else if (k == "local_versus") ok = boolean(w.local_versus);
        else if (k == "local_two_humans") ok = boolean(w.local_two_humans);
        else if (k == "progress_cleared") ok = boolean(w.progress_cleared);
        else if (k == "reconnected") ok = boolean(w.reconnected);
        else if (k == "not_leaver") ok = boolean(w.not_leaver);
        else if (k == "revenge") ok = boolean(w.revenge);
        else if (k == "rematch") ok = boolean(w.rematch);
        else { err = "unknown where key '" + k + "'"; return false; }
        if (!ok) { err = "bad value for where key '" + k + "'"; return false; }
    }
    return true;
}

bool LoadCatalogue(std::string_view text, Catalogue& out, std::string& err)
{
    out = Catalogue{};
    json j = json::parse(text.begin(), text.end(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) { err = "not a JSON object"; return false; }
    try {
        const int v = j.value("v", 0);
        if (v < 1 || v > kCatalogueVersion) { err = "unsupported catalogue version " + std::to_string(v); return false; }
        out.version = v;
        out.rules = j.value("rules", 1);
        out.min_fight_s = j.value("min_fight_s", 20.0);
        out.same_opponent_full_weight = j.value("same_opponent_full_weight", 10);
        if (!j.contains("feats") || !j["feats"].is_array()) { err = "no feats array"; return false; }
        std::set<std::string> ids;
        for (const auto& fj : j["feats"]) {
            Feat f;
            f.id = fj.at("id").get<std::string>();
            const std::string where_err = "feat " + f.id + ": ";
            if (f.id.empty() || f.id.size() > 32 || f.id.find(':') != std::string::npos) { err = "bad feat id '" + f.id + "'"; return false; }
            if (!ids.insert(f.id).second) { err = "repeated feat id " + f.id; return false; }
            f.family = fj.value("family", "");
            f.name = fj.at("name").get<std::string>();
            f.text = fj.value("text", "");
            const std::string metric = fj.at("metric").get<std::string>();
            bool found = false;
            for (const auto& [name, m] : kMetrics)
                if (metric == name) { f.metric = m; found = true; }
            if (!found) { err = where_err + "unknown metric '" + metric + "'"; return false; }
            f.of = fj.value("of", "");
            f.count_of = fj.value("count_of", "");
            const bool needs_of = f.metric == Metric::Distinct || f.metric == Metric::MaxPer || f.metric == Metric::MaxStreakPer ||
                                  f.metric == Metric::MaxDistinctPer;
            if (needs_of && !KnownKey(f.of)) { err = where_err + "bad 'of' '" + f.of + "'"; return false; }
            if (f.metric == Metric::MaxDistinctPer && !KnownKey(f.count_of)) { err = where_err + "bad 'count_of'"; return false; }
            if (f.metric == Metric::SumHours) {
                if (f.of != "fight" && f.of != "training") { err = where_err + "sum_hours needs of fight|training"; return false; }
                if (f.of == "training") f.where.names_training = true;
            }
            std::string e;
            if (fj.contains("where") && !ParseWhere(fj["where"], f.where, e)) { err = where_err + e; return false; }
            if (fj.contains("among") && !ParseWhere(fj["among"], f.among, e)) { err = where_err + e; return false; }
            if (f.of == "training") f.where.names_training = true;
            f.stars = fj.value("stars", 10);
            if (!fj.contains("tiers") || !fj["tiers"].is_array() || fj["tiers"].empty() || fj["tiers"].size() > 3) {
                err = where_err + "needs 1 to 3 tiers";
                return false;
            }
            for (const auto& t : fj["tiers"]) {
                const int64_t x = t.get<int64_t>();
                if (x <= 0 || (!f.tiers.empty() && x <= f.tiers.back())) { err = where_err + "tiers must be positive and ascending"; return false; }
                f.tiers.push_back(x);
            }
            out.feats.push_back(std::move(f));
        }
        if (j.contains("sets")) {
            for (const auto& sj : j["sets"]) {
                FeatSet s;
                s.id = sj.at("id").get<std::string>();
                s.title = sj.at("title").get<std::string>();
                for (const auto& nj : sj.at("needs")) {
                    SetNeed n{nj.at("feat").get<std::string>(), nj.value("tier", 1)};
                    if (n.tier < 1 || n.tier > 3) { err = "set " + s.id + ": bad tier"; return false; }
                    const Feat* f = out.Find(n.feat);
                    if (!f || (int)f->tiers.size() < n.tier) s.pending = true;
                    s.needs.push_back(std::move(n));
                }
                if (s.needs.empty()) { err = "set " + s.id + " needs feats"; return false; }
                out.sets.push_back(std::move(s));
            }
        }
    } catch (const json::exception& ex) {
        err = std::string("catalogue: ") + ex.what();
        return false;
    }
    return true;
}

bool LoadCatalogueFile(const fs::path& file, Catalogue& out, std::string& err)
{
    std::ifstream in(file, std::ios::binary);
    if (!in) { err = "cannot open the catalogue"; return false; }
    std::ostringstream ss;
    ss << in.rdbuf();
    return LoadCatalogue(ss.str(), out, err);
}

// ---- evaluation ------------------------------------------------------------------------------------------------------------------------
namespace {

struct Info {
    const MatchRecord* r = nullptr;
    double weight = 1.0;
    bool revenge = false;
    bool rematch = false;
    std::optional<int64_t> idle_days;   // days since the previous eligible match
};

double FightSeconds(const MatchRecord& r) { return r.fight_frames ? (double)*r.fight_frames / 30.0 : -1.0; }

bool FourHumans(const MatchRecord& r)
{
    for (const auto& side : r.sides) {
        if (side.members.size() != 2) return false;
        for (const auto& s : side.members)
            if (s.kind == SeatKind::Com) return false;
    }
    return true;
}

bool LocalTwoHumans(const MatchRecord& r)
{
    const auto& m = r.sides[(size_t)r.me_side].members;
    return m.size() == 2 && m[0].kind == SeatKind::Pad && m[1].kind == SeatKind::Pad;
}

bool LocalVersus(const MatchRecord& r)
{
    if (r.Online()) return false;
    for (const auto& s : r.sides[(size_t)(1 - r.me_side)].members)
        if (s.kind == SeatKind::Pad && !s.who.empty()) return true;
    return false;
}

template <class T>
bool In(const std::vector<T>& v, T x) { return std::find(v.begin(), v.end(), x) != v.end(); }

bool Matches(const Where& w, const Info& i)
{
    const MatchRecord& r = *i.r;
    if (r.mode == Mode::Training && !w.names_training) return false;
    if (!w.modes.empty() && !In(w.modes, r.mode)) return false;
    if (w.online && r.Online() != *w.online) return false;
    if (w.result && r.result != *w.result) return false;
    if (!w.ends.empty() && !In(w.ends, r.end)) return false;
    if (!w.trusts.empty() && !In(w.trusts, r.trust)) return false;
    if (w.my_points && r.MyPoints() != w.my_points) return false;       // absent never matches
    if (w.their_points && r.TheirPoints() != w.their_points) return false;
    const double secs = FightSeconds(r);
    if (w.min_fight_s && (secs < 0 || secs < *w.min_fight_s)) return false;
    if (w.max_fight_s && (secs < 0 || secs > *w.max_fight_s)) return false;
    if (w.partner_human && (!r.HumanPartner().empty()) != *w.partner_human) return false;
    if (w.four_humans && FourHumans(r) != *w.four_humans) return false;
    if (w.local_versus && LocalVersus(r) != *w.local_versus) return false;
    if (w.local_two_humans && LocalTwoHumans(r) != *w.local_two_humans) return false;
    if (w.progress_cleared && (r.cleared && !r.progress.empty()) != *w.progress_cleared) return false;
    if (w.reconnected && r.reconnected != *w.reconnected) return false;
    if (w.not_leaver && (r.forfeit != Forfeit::Me) != *w.not_leaver) return false;
    if (w.revenge && i.revenge != *w.revenge) return false;
    if (w.rematch && i.rematch != *w.rematch) return false;
    if (w.after_idle_days && (!i.idle_days || *i.idle_days < *w.after_idle_days)) return false;
    return true;
}

std::vector<std::string> Keys(const std::string& of, const MatchRecord& r)
{
    std::vector<std::string> k;
    if (of == "fighter") { if (auto x = r.MyFighter()) k.push_back(std::to_string(*x)); }
    else if (of == "partner") { if (auto x = r.Partner()) k.push_back(std::to_string(*x)); }
    else if (of == "partner_human") { auto p = r.HumanPartner(); if (!p.empty()) k.push_back(p); }
    else if (of == "opponent") { auto o = r.Opponent(); if (!o.empty()) k.push_back(o); }
    else if (of == "stage") { if (r.stage) k.push_back(std::to_string(*r.stage)); }
    else if (of == "pair") { if (r.Partner()) { auto p = r.Pair(); k.push_back(std::to_string(p.first) + "-" + std::to_string(p.second)); } }
    else if (of == "support") { const Seat* s = r.MySeat(); if (s && s->support) k.push_back(std::to_string(*s->support)); }
    else if (of == "build") { if (!r.build.empty()) k.push_back(r.build); }
    else if (of == "date") { if (!r.date.empty()) k.push_back(r.date); }
    else if (of == "progress") { if (!r.progress.empty()) k.push_back(ToString(r.mode) + std::string(":") + r.progress); }
    else if (of == "mode") k.push_back(ToString(r.mode));
    return k;
}

std::vector<Info> Eligible(const Catalogue& cat, const RecordSet& records)
{
    std::vector<Info> out;
    std::unordered_map<std::string, int> per_day_opp;
    std::unordered_map<std::string, Result> last_vs;
    const MatchRecord* prev = nullptr;
    out.reserve(records.Size());
    for (const auto& r : records.All()) {
        if (!r.Counted() || r.opponent_idle) continue;
        const double secs = FightSeconds(r);
        if (secs >= 0 && secs < cat.min_fight_s && r.mode != Mode::Training) continue;
        Info i;
        i.r = &r;
        if (r.mode != Mode::Training) {
            const std::string opp = r.Opponent();
            if (!opp.empty()) {
                if (++per_day_opp[r.date + "|" + opp] > cat.same_opponent_full_weight) i.weight = 0.5;
                auto it = last_vs.find(opp);
                i.revenge = r.result == Result::Win && it != last_vs.end() && it->second == Result::Loss;
                last_vs[opp] = r.result;
                i.rematch = prev && prev->Opponent() == opp;
            }
            if (prev) i.idle_days = (r.when - prev->when) / 86400;
            prev = &r;
        }
        out.push_back(i);
    }
    return out;
}

int TierOf(const Feat& f, double value)
{
    int t = 0;
    for (auto x : f.tiers)
        if (value + 1e-9 >= (double)x) ++t;
    return t;
}

} // namespace

std::vector<FeatProgress> Evaluate(const Catalogue& cat, const RecordSet& records)
{
    const std::vector<Info> el = Eligible(cat, records);
    std::optional<std::map<uint16_t, int64_t>> mastery;
    std::vector<FeatProgress> out;
    out.reserve(cat.feats.size());
    for (const auto& f : cat.feats) {
        double value = 0;
        switch (f.metric) {
        case Metric::Count:
            for (const auto& i : el)
                if (Matches(f.where, i)) value += i.weight;
            break;
        case Metric::Distinct: {
            std::set<std::string> s;
            for (const auto& i : el)
                if (Matches(f.where, i))
                    for (auto& k : Keys(f.of, *i.r)) s.insert(std::move(k));
            value = (double)s.size();
            break;
        }
        case Metric::MaxPer: {
            std::unordered_map<std::string, double> m;
            for (const auto& i : el)
                if (Matches(f.where, i))
                    for (auto& k : Keys(f.of, *i.r)) value = std::max(value, m[k] += i.weight);
            break;
        }
        case Metric::BestStreak: {
            int64_t run = 0, best = 0;
            for (const auto& i : el) {
                if (!Matches(f.among, i)) continue;
                run = Matches(f.where, i) ? run + 1 : 0;
                best = std::max(best, run);
            }
            value = (double)best;
            break;
        }
        case Metric::MaxStreakPer: {
            std::unordered_map<std::string, int64_t> run;
            int64_t best = 0;
            for (const auto& i : el) {
                if (!Matches(f.among, i)) continue;
                const bool hit = Matches(f.where, i);
                for (const auto& k : Keys(f.of, *i.r)) {
                    auto& x = run[k];
                    x = hit ? x + 1 : 0;
                    best = std::max(best, x);
                }
            }
            value = (double)best;
            break;
        }
        case Metric::MaxDistinctPer: {
            std::unordered_map<std::string, std::set<std::string>> m;
            for (const auto& i : el) {
                if (!Matches(f.where, i)) continue;
                const auto inner = Keys(f.count_of, *i.r);
                for (const auto& k : Keys(f.of, *i.r)) {
                    auto& s = m[k];
                    s.insert(inner.begin(), inner.end());
                    value = std::max(value, (double)s.size());
                }
            }
            break;
        }
        case Metric::SumHours:
            for (const auto& i : el) {
                if (!Matches(f.where, i)) continue;
                if (f.of == "training") {
                    if (i.r->mode == Mode::Training && i.r->training_ms) value += (double)*i.r->training_ms / 3600000.0;
                } else if (i.r->mode != Mode::Training && i.r->fight_frames) {
                    value += (double)*i.r->fight_frames / 30.0 / 3600.0;
                }
            }
            break;
        case Metric::BestRunWeeks: {
            std::set<int64_t> weeks;
            for (const auto& i : el)
                if (Matches(f.where, i))
                    if (auto d = DayNumber(i.r->date)) weeks.insert((*d + 3) / 7);   // Monday-based weeks (1970-01-01 was a Thursday)
            int64_t run = 0, best = 0, last = INT64_MIN;
            for (auto w : weeks) {
                run = (last != INT64_MIN && w == last + 1) ? run + 1 : 1;
                best = std::max(best, run);
                last = w;
            }
            value = (double)best;
            break;
        }
        case Metric::MasteryCount: {
            if (!mastery) mastery = records.MasteryPoints();
            for (const auto& [fighter, pts] : *mastery)
                if (StarsFor(pts) >= f.stars) value += 1;
            break;
        }
        case Metric::FeatsReached: break;   // after the others
        }
        FeatProgress p;
        p.id = f.id;
        p.value = value;
        out.push_back(std::move(p));
    }
    int reached = 0;
    for (size_t n = 0; n < out.size(); ++n) {
        const Feat& f = cat.feats[n];
        if (f.metric != Metric::FeatsReached) {
            out[n].tier = TierOf(f, out[n].value);
            if (out[n].tier > 0) ++reached;
        }
    }
    for (size_t n = 0; n < out.size(); ++n) {
        const Feat& f = cat.feats[n];
        if (f.metric == Metric::FeatsReached) {
            out[n].value = reached;
            out[n].tier = TierOf(f, reached);
        }
        if ((size_t)out[n].tier < f.tiers.size()) out[n].next = f.tiers[(size_t)out[n].tier];
    }
    return out;
}

// ---- ledgers ---------------------------------------------------------------------------------------------------------------------------
EventLedger::EventLedger(fs::path file) : log_(std::move(file), false) {}

size_t EventLedger::Load()
{
    ids_.clear();
    log_.Read([&](std::string_view line, bool) {
        json j = json::parse(line.begin(), line.end(), nullptr, false);
        if (!j.is_discarded() && j.is_object() && j.contains("e") && j["e"].is_string()) ids_.insert(j["e"].get<std::string>());
    });
    return ids_.size();
}

bool EventLedger::Write(std::string_view e, const std::string& line)
{
    if (Has(e)) return true;
    std::error_code ec;
    fs::create_directories(log_.Path().parent_path(), ec);
    if (!log_.Append(line)) return false;
    ids_.insert(std::string(e));
    return true;
}

bool EventLedger::Append(std::string_view e, int64_t t, std::string_view key, const std::string& value)
{
    json j;
    j["e"] = std::string(e);
    j["t"] = t;
    j[std::string(key)] = value;
    return Write(e, j.dump(-1, ' ', false, json::error_handler_t::replace));
}

bool EventLedger::Append(std::string_view e, int64_t t, std::string_view key, int value)
{
    json j;
    j["e"] = std::string(e);
    j["t"] = t;
    j[std::string(key)] = value;
    return Write(e, j.dump());
}

Book::Book(fs::path profile_dir) : feats_(profile_dir / kFeatsLedgerFile), titles_(profile_dir / kTitlesLedgerFile) {}

void Book::Load()
{
    feats_.Load();
    titles_.Load();
}

int Book::Tier(std::string_view feat) const
{
    for (int t = 3; t >= 1; --t)
        if (feats_.Has(FeatEvent(feat, t))) return t;
    return 0;
}

bool Book::HasTitle(std::string_view id) const { return titles_.Has("title:" + std::string(id)); }

std::vector<std::string> Book::CompletedSets(const Catalogue& cat) const
{
    std::vector<std::string> out;
    for (const auto& s : cat.sets) {
        if (s.pending) continue;
        bool all = true;
        for (const auto& n : s.needs)
            if (!feats_.Has(FeatEvent(n.feat, n.tier))) { all = false; break; }
        if (all) out.push_back(s.id);
    }
    return out;
}

CommitReport Book::Commit(const Catalogue& cat, const RecordSet& records, Xp::Ledger& xp, int64_t now)
{
    CommitReport rep;
    for (const auto& p : Evaluate(cat, records)) {
        for (int t = 1; t <= p.tier; ++t) {
            const std::string e = FeatEvent(p.id, t);
            Unlock u{p.id, t, 0};
            bool fresh = false;
            if (!feats_.Has(e)) {
                if (!feats_.Append(e, now, "rules_ver", cat.rules)) { rep.io_error = true; continue; }
                fresh = true;
            }
            if (!xp.Has(e)) {   // also fills in an XP line lost to a crash between the two appends
                auto res = xp.Append(Xp::FeatGrant(p.id, t, now));
                if (res.status == Xp::Ledger::Status::Granted) u.xp = res.grant.xp;
                else if (res.status == Xp::Ledger::Status::IoError) rep.io_error = true;
            }
            if (fresh) rep.unlocked.push_back(u);
        }
    }
    for (const auto& set_id : CompletedSets(cat)) {
        const std::string e = "title:set:" + set_id;
        if (titles_.Has(e)) continue;
        if (titles_.Append(e, now, "from", "set:" + set_id)) rep.titles.push_back("set:" + set_id);
        else rep.io_error = true;
    }
    return rep;
}

std::vector<std::string> Book::CommitLevelTitles(int level, int64_t now)
{
    std::vector<std::string> out;
    std::vector<int> levels;
    for (const auto& r : Xp::RewardTable())
        if (r.level <= level && !r.title.empty()) levels.push_back(r.level);
    for (int l = 60; l <= level; l += 10) levels.push_back(l);
    for (int l : levels) {
        const std::string e = "title:vol:" + std::to_string(l);
        if (titles_.Has(e)) continue;
        if (titles_.Append(e, now, "from", "vol:" + std::to_string(l))) out.push_back("vol:" + std::to_string(l));
    }
    return out;
}

} // namespace JStars::Profile::Feats
