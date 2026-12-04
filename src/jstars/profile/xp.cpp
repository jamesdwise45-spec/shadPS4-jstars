// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// xp.cpp -- see xp.h.

#include "xp.h"
#include "profile_store.h"

#include <cstdio>
#include <ctime>
#include <fstream>
#include <set>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

namespace JStars::Profile::Xp {

namespace fs = std::filesystem;
using json = nlohmann::json;

// ---- curve -----------------------------------------------------------------------------------------------------------------------------
int64_t Need(int level, int /*curve*/)
{
    if (level < 1) level = 1;
    return 50 + 25 * (int64_t)(std::min(level, 60) - 1);
}

int64_t TotalFor(int level, int curve)
{
    if (level <= 1) return 0;
    const int64_t l = std::min(level, 61);
    int64_t t = 50 * (l - 1) + 25 * (l - 1) * (l - 2) / 2;   // T(L) for L <= 61
    if (level > 61) t += (int64_t)(level - 61) * Need(60, curve);
    return t;
}

int LevelFor(int64_t total, int curve)
{
    if (total <= 0) return 1;
    int level = 1;
    while (level < 61 && total >= TotalFor(level + 1, curve)) ++level;
    if (level == 61) level += (int)((total - TotalFor(61, curve)) / Need(60, curve));
    return level;
}

Progress ProgressFor(int64_t total, int peak, int curve)
{
    Progress p;
    p.total = std::max<int64_t>(0, total);
    const int lv = LevelFor(p.total, curve);
    p.level = std::max(lv, peak);
    p.into = std::max<int64_t>(0, p.total - TotalFor(p.level, curve));
    p.need = Need(p.level, curve);
    return p;
}

std::string Thousands(int64_t v)
{
    std::string digits = std::to_string(v < 0 ? -v : v), out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return v < 0 ? "-" + out : out;
}

std::string VolLabel(int level) { return "Vol. " + std::to_string(std::max(1, level)); }

std::string ProgressLabel(const Progress& p)
{
    return Thousands(p.into) + " / " + Thousands(p.need) + " to " + VolLabel(p.level + 1);
}

// ---- titles ----------------------------------------------------------------------------------------------------------------------------
const std::vector<LevelReward>& RewardTable()
{
    static const std::vector<LevelReward> t = {
        {1, "First Issue", "default card frame, default launcher theme"},
        {3, "", "portrait frame: Ink Line"},
        {5, "Back-Issue Hunter", "card frame: Screen Tone"},
        {8, "", "launcher theme 2"},
        {10, "Weekly Reader", "portrait frame: Speed Lines"},
        {15, "Dog-Eared Pages", "card frame: Color Page"},
        {20, "Tankobon Shelf", "launcher theme 3"},
        {25, "Anniversary Issue", "portrait frame: Gold Foil"},
        {30, "Crossover Regular", "card frame: Double Spread"},
        {35, "Bound Edition", "launcher theme 4"},
        {40, "Hall of Panels", "portrait frame: Embossed"},
        {50, "Golden Volume", "card frame: Golden Volume, launcher theme 5"},
    };
    return t;
}

std::string Roman(int n)
{
    static const std::pair<int, const char*> parts[] = {{1000, "M"}, {900, "CM"}, {500, "D"}, {400, "CD"}, {100, "C"}, {90, "XC"},
                                                        {50, "L"},   {40, "XL"},  {10, "X"},  {9, "IX"},   {5, "V"},   {4, "IV"},
                                                        {1, "I"}};
    std::string s;
    for (const auto& [v, r] : parts)
        while (n >= v) { s += r; n -= v; }
    return s;
}

static std::string CollectorTitle(int level) { return "Volume Collector " + Roman((level - 50) / 10); }

std::string TitleAt(int level)
{
    if (level >= 60) return CollectorTitle(level - level % 10);
    std::string t;
    for (const auto& r : RewardTable())
        if (r.level <= level && !r.title.empty()) t = r.title;
    return t;
}

std::vector<std::string> TitlesUpTo(int level)
{
    std::vector<std::string> out;
    for (const auto& r : RewardTable())
        if (r.level <= level && !r.title.empty()) out.push_back(r.title);
    for (int l = 60; l <= level; l += 10) out.push_back(CollectorTitle(l));
    return out;
}

std::optional<LevelReward> NextReward(int level)
{
    for (const auto& r : RewardTable())
        if (r.level > level) return r;
    const int next = level < 60 ? 60 : level - level % 10 + 10;
    return LevelReward{next, CollectorTitle(next), "a numeral on the card's spine"};
}

// ---- rules -----------------------------------------------------------------------------------------------------------------------------
const Rules& RulesFor(int /*version*/)
{
    static const Rules v1{};
    return v1;
}

// ---- facts -----------------------------------------------------------------------------------------------------------------------------
MatchFacts FactsFromRecord(const MatchRecord& r, const RecordSet* history)
{
    MatchFacts f;
    f.record_id = r.id;
    f.mode = r.mode;
    f.trust = r.trust;
    f.won = r.result == Result::Win;
    f.draw = r.result == Result::Draw;
    f.date = r.date;
    f.t = r.when;
    f.fight_frames = r.fight_frames;
    f.active_permille = r.active_permille;
    if (auto x = r.MyFighter()) f.fighters.push_back(*x);
    f.versus = r.Opponent();
    f.human_partner = r.mode == Mode::Friendly2v2 && !r.HumanPartner().empty();
    f.reconnected = r.reconnected;
    f.leaver = r.forfeit == Forfeit::Me;
    f.opponent_left = r.forfeit == Forfeit::Them;
    f.ineligible = !r.ineligible.empty();
    f.disputed = r.disputed;
    f.no_result = r.result == Result::NoResult;
    f.progress = r.progress;
    f.cleared = r.cleared;
    f.training_ms = r.training_ms;
    if (history && CountsForMastery(r)) {
        const auto fighter = r.MyFighter();
        const auto pair = r.Pair();
        const bool has_pair = r.Partner().has_value();
        int64_t pts = 0, pair_pts = 0;
        for (const auto& h : history->All()) {
            if (CountsForMastery(h)) {
                const int64_t add = 10 + (h.Won() ? 5 : 0);
                if (fighter && h.MyFighter() == fighter) pts += add;
                if (has_pair && h.Partner() && h.Pair() == pair) pair_pts += add;
            }
            if (h.id == r.id) break;
        }
        if (fighter) f.mastery_points.push_back({*fighter, pts});
        if (has_pair) f.pair_points.push_back({pair, pair_pts});
    }
    if (history && f.won && !f.versus.empty() && r.Online()) {
        const std::string rival = history->Rival(r.when - 1);
        if (rival == f.versus) f.beaten_rival = rival;
    }
    return f;
}

// ---- grants ----------------------------------------------------------------------------------------------------------------------------
std::string GrantLine(const Grant& g)
{
    json j;
    j["e"] = g.e;
    j["k"] = g.k;
    j["xp"] = g.xp;
    j["r"] = g.r;
    j["t"] = g.t;
    j["src"] = g.src;
    if (!g.d.empty()) j["d"] = g.d;
    if (!g.vs.empty()) j["vs"] = g.vs;
    j["tr"] = ToString(g.tr);
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

static std::optional<Grant> GrantFromJson(const json& j)
{
    if (!j.is_object()) return std::nullopt;
    Grant g;
    try {
        if (!j.contains("e") || !j["e"].is_string() || !j.contains("xp") || !j["xp"].is_number_integer()) return std::nullopt;
        g.e = j["e"].get<std::string>();
        g.xp = j["xp"].get<int64_t>();
        if (g.e.empty() || g.xp < 0 || g.xp > 1000000) return std::nullopt;
        if (j.contains("k")) g.k = j["k"].get<std::string>();
        g.r = j.contains("r") ? j["r"].get<int>() : 1;
        if (j.contains("t")) g.t = j["t"].get<int64_t>();
        if (j.contains("src")) g.src = j["src"].get<std::string>();
        if (j.contains("d")) g.d = j["d"].get<std::string>();
        if (j.contains("vs")) g.vs = j["vs"].get<std::string>();
        if (j.contains("tr")) {
            auto t = TrustFromString(j["tr"].get<std::string>());
            if (!t) return std::nullopt;
            g.tr = *t;
        }
    } catch (const json::exception&) {
        return std::nullopt;
    }
    return g;
}

std::optional<Grant> ParseGrantLine(std::string_view text)
{
    json j = json::parse(text.begin(), text.end(), nullptr, false);
    if (j.is_discarded()) return std::nullopt;
    return GrantFromJson(j);
}

std::vector<Grant> XpFor(const MatchFacts& f, const Context& ctx, const Rules& R)
{
    std::vector<Grant> out;
    if (f.record_id.empty() || f.mode == Mode::Unknown) return out;
    if (f.never_counted || f.no_result) return out;          // A9, desync
    if (f.ineligible || f.disputed || f.leaver) return out;  // A6, A8, A5 (leaver)
    if (f.active_permille && *f.active_permille < R.idle_active_permille) return out;   // A2

    auto known = [&](const std::string& e) { return ctx.find && ctx.find(e) != nullptr; };
    auto add = [&](std::string e, const char* k, int64_t xp, std::string vs = {}) {
        if (xp <= 0 || known(e)) return;
        for (const auto& g : out)
            if (g.e == e) return;
        Grant g;
        g.e = std::move(e);
        g.k = k;
        g.xp = xp;
        g.r = R.version;
        g.t = f.t;
        g.src = f.record_id;
        g.d = f.date;
        g.vs = std::move(vs);
        g.tr = f.trust;
        out.push_back(std::move(g));
    };

    if (f.mode == Mode::Training) {   // 2 per full minute of active fight time, at most 10 a session; nothing else
        const int64_t minutes = f.training_ms.value_or(0) / 60000;
        add("match:" + f.record_id, "training", std::min<int64_t>(R.training_max, minutes * R.training_per_minute));
        return out;
    }

    const bool won = f.won || f.opponent_left;               // A5: the player who stayed gets participation + win
    const bool short_match = f.fight_frames && *f.fight_frames < R.short_frames;   // A1
    int64_t part = short_match ? R.short_participation : (f.mode == Mode::Ranked1v1 ? R.participation_ranked : R.participation);
    if (!short_match && f.human_partner) part += R.human_partner_bonus;
    if (!short_match && f.reconnected) part += R.reconnect_bonus;
    add("match:" + f.record_id, "participation", part, f.versus);

    const bool capped = !f.versus.empty() && ctx.pair_matches_today >= R.pair_daily_win_cap;   // A3 offline, A4 online
    if (won && !short_match && !capped) add("win:" + f.record_id, "win", R.win_bonus);

    if (!short_match && !ctx.daily_paused && !f.date.empty()) {   // A1, A7
        add("day:" + f.date + ":first", "day_first", R.daily_first);
        if (won) add("day:" + f.date + ":firstwin", "day_first_win", R.daily_first_win);
    }

    for (auto fighter : f.fighters) add("fighter:" + std::to_string(fighter) + ":first", "fighter_first", R.fighter_first);
    for (const auto& [fighter, pts] : f.mastery_points)
        for (int star = 1; star <= StarsFor(pts); ++star)
            add("mastery:" + std::to_string(fighter) + ":" + std::to_string(star), "mastery_star", R.mastery_star);
    for (const auto& [pair, pts] : f.pair_points)
        for (int star = 1; star <= PairStarsFor(pts); ++star)
            add("pair:" + std::to_string(pair.first) + "-" + std::to_string(pair.second) + ":" + std::to_string(star), "pair_star",
                R.pair_star);

    if (IsOnline(f.mode) && !f.versus.empty() && !known("opp:" + f.versus) && ctx.new_opponents_today < R.new_opponent_daily_max)
        add("opp:" + f.versus, "new_opponent", R.new_opponent);
    if (won && !f.beaten_rival.empty()) add("rival:" + f.beaten_rival, "rival_first_beaten", R.rival_first_beaten);

    if (f.cleared && !f.progress.empty()) {
        if (f.mode == Mode::Arcade) {
            const std::string first = "course:" + f.progress + ":first";
            const Grant* g = ctx.find ? ctx.find(first) : nullptr;
            if (!g) add(first, "course_first", R.arcade_first_clear);
            else if (g->src != f.record_id) add("course:" + f.progress + ":clear:" + f.record_id, "course_clear", R.arcade_later_clear);
        } else if (f.mode == Mode::VictoryRoad) {
            add("vr:" + f.progress, "vr_first", R.vr_first_clear);
        } else if (f.mode == Mode::JAdventure) {
            add("adv:" + f.progress, "adv_chapter", R.adventure_chapter);
        }
    }
    return out;
}

static Grant Plain(std::string e, const char* k, int64_t xp, int64_t t, int r)
{
    Grant g;
    g.e = std::move(e);
    g.k = k;
    g.xp = xp;
    g.t = t;
    g.r = r;
    return g;
}

Grant FeatGrant(std::string_view feat_id, int tier, int64_t t, const Rules& R)
{
    tier = std::clamp(tier, 1, 3);
    return Plain("feat:" + std::string(feat_id) + ":" + std::to_string(tier), "feat", R.feat_tier[(size_t)tier - 1], t, R.version);
}

Grant SeasonPlacedGrant(int season, int64_t t, const Rules& R)
{
    return Plain("season:" + std::to_string(season) + ":placed", "season_placed", R.season_placed, t, R.version);
}

Grant SeasonClaimGrant(int season, int64_t t, const Rules& R)
{
    return Plain("season:" + std::to_string(season) + ":claim", "season_claim", R.season_claim, t, R.version);
}

// ---- local dates ---------------------------------------------------------------------------------------------------------------------
int64_t SystemUtcOffset(int64_t utc)
{
    const std::time_t tt = (std::time_t)utc;
    std::tm lt{};
#ifdef _WIN32
    if (localtime_s(&lt, &tt) != 0) return 0;
#else
    if (!localtime_r(&tt, &lt)) return 0;
#endif
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    const auto days = DayNumber(buf);
    if (!days) return 0;
    const int64_t local = *days * 86400 + lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
    return local - utc;
}

std::string LocalDate(int64_t utc, const OffsetFn& offset)
{
    return CivilDate(utc + (offset ? offset(utc) : 0));
}

// ---- ledger ----------------------------------------------------------------------------------------------------------------------------
Ledger::Ledger(fs::path profile_dir) : dir_(std::move(profile_dir)), log_(dir_ / kLedgerFile, false) {}

static bool ReadText(const fs::path& p, std::string& out)
{
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return !in.bad();
}

void Ledger::Index(const Grant& g)
{
    order_.push_back(g.e);
    total_ += g.xp;
    by_trust_[(size_t)g.tr] += g.xp;
    if (!g.d.empty() && g.d > newest_date_) newest_date_ = g.d;
    if (g.k == "participation" && !g.d.empty() && !g.vs.empty()) ++pair_count_[g.d + "|" + g.vs];
    if (g.k == "new_opponent" && !g.d.empty()) ++new_opp_count_[g.d];
    grants_.emplace(g.e, g);
}

uint64_t Ledger::IdSetHash() const
{
    std::vector<std::string> ids(order_);
    std::sort(ids.begin(), ids.end());
    uint64_t h = 1469598103934665603ull;
    for (const auto& id : ids) {
        for (unsigned char c : id) { h ^= c; h *= 1099511628211ull; }
        h ^= 0xFF;
        h *= 1099511628211ull;
    }
    return h;
}

static std::vector<std::pair<int, fs::path>> Backups(const fs::path& dir)
{
    std::vector<std::pair<int, fs::path>> out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    const std::string prefix = std::string(kLedgerFile) + ".";
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.size() <= prefix.size() + 4 || name.compare(0, prefix.size(), prefix) != 0 || name.substr(name.size() - 4) != ".bak")
            continue;
        const std::string num = name.substr(prefix.size(), name.size() - prefix.size() - 4);
        if (num.empty() || num.size() > 9 || num.find_first_not_of("0123456789") != std::string::npos) continue;
        out.push_back({std::stoi(num), e.path()});
    }
    std::sort(out.begin(), out.end());
    return out;
}

Ledger::LoadReport Ledger::Load()
{
    LoadReport rep;
    grants_.clear();
    order_.clear();
    total_ = 0;
    by_trust_ = {};
    peak_ = 1;
    newest_date_.clear();
    pair_count_.clear();
    new_opp_count_.clear();
    generation_ = 0;
    log_ = LineLog(dir_ / kLedgerFile, false);

    std::error_code ec;
    const fs::path snap = dir_ / kSnapshotFile;
    if (fs::exists(snap, ec)) {
        std::string text;
        json j;
        bool ok = ReadText(snap, text);
        if (ok) {
            j = json::parse(text, nullptr, false);
            ok = !j.is_discarded() && j.is_object() && j.value("v", 0) == kSnapshotVersion && j.contains("grants") &&
                 j["grants"].is_array();
        }
        if (ok) {
            for (const auto& gj : j["grants"]) {
                auto g = GrantFromJson(gj);
                if (!g || grants_.count(g->e)) { ok = false; break; }
                Index(*g);
            }
            ok = ok && j.value("total", (int64_t)-1) == total_ && j.value("ids_hash", std::string()) == std::to_string(IdSetHash());
        }
        if (ok) {
            rep.snapshot = true;
            generation_ = j.value("gen", 0);
            peak_ = std::max(peak_, j.value("peak", 1));
        } else {   // fall back to the backups, which hold every earlier line
            rep.snapshot_bad = true;
            grants_.clear();
            order_.clear();
            total_ = 0;
            by_trust_ = {};
            newest_date_.clear();
            pair_count_.clear();
            new_opp_count_.clear();
        }
    }
    if (!rep.snapshot) {
        for (const auto& [n, path] : Backups(dir_)) {
            LineLog bak(path, false);
            bak.Read([&](std::string_view line, bool) {
                auto g = ParseGrantLine(line);
                if (g && !grants_.count(g->e)) Index(*g);
            });
            ++rep.backups_read;
            generation_ = std::max(generation_, n);
        }
    }
    auto r = log_.Read([&](std::string_view line, bool) {
        auto g = ParseGrantLine(line);
        if (!g) { ++rep.bad; return; }
        if (grants_.count(g->e)) { ++rep.duplicates; return; }   // a crash between snapshot and move, or a hand-copied line
        Index(*g);
        ++rep.lines;
    });
    rep.torn = r.torn;
    lines_in_file_ = r.lines + r.bad;

    std::string text;
    if (ReadText(dir_ / kPeakFile, text)) {
        json j = json::parse(text, nullptr, false);
        if (!j.is_discarded() && j.is_object() && j.contains("peak") && j["peak"].is_number_integer())
            peak_ = std::max(peak_, j["peak"].get<int>());
    }
    return rep;
}

bool Ledger::Has(std::string_view e) const { return grants_.count(std::string(e)) != 0; }

const Grant* Ledger::Find(std::string_view e) const
{
    auto it = grants_.find(std::string(e));
    return it == grants_.end() ? nullptr : &it->second;
}

Ledger::AppendResult Ledger::Append(const Grant& g)
{
    AppendResult res;
    res.grant = g;
    if (g.e.empty() || g.e.size() > 512 || g.xp < 0) return res;   // Invalid
    if (const Grant* old = Find(g.e)) {
        res.status = Status::Known;
        res.grant = *old;
        return res;
    }
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (!log_.Append(GrantLine(g))) {
        res.status = Status::IoError;
        return res;
    }
    Index(g);
    ++lines_in_file_;
    res.status = Status::Granted;
    if ((int)lines_in_file_ >= compact_every_) Compact();   // a failure is retried at the next append
    return res;
}

Context Ledger::ContextFor(const MatchFacts& f) const
{
    Context c;
    c.find = [this](std::string_view e) { return Find(e); };
    if (!f.versus.empty()) {
        auto it = pair_count_.find(f.date + "|" + f.versus);
        c.pair_matches_today = it == pair_count_.end() ? 0 : it->second;
        if (const Grant* own = Find("match:" + f.record_id); own && own->d == f.date && own->vs == f.versus)
            --c.pair_matches_today;   // a retried commit: this match is not "earlier"
    }
    auto it = new_opp_count_.find(f.date);
    c.new_opponents_today = it == new_opp_count_.end() ? 0 : it->second;
    c.daily_paused = !newest_date_.empty() && !f.date.empty() && f.date < newest_date_;
    return c;
}

std::vector<Ledger::AppendResult> Ledger::Commit(const MatchFacts& f, const Rules& rules)
{
    std::vector<AppendResult> out;
    for (const auto& g : XpFor(f, ContextFor(f), rules)) out.push_back(Append(g));
    return out;
}

bool Ledger::NoteShown(int level)
{
    if (level <= peak_) return true;
    json j;
    j["v"] = 1;
    j["peak"] = level;
    j["curve"] = kCurveVersion;
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (!WriteFileAtomic(dir_ / kPeakFile, j.dump(2) + "\n")) return false;
    peak_ = level;
    return true;
}

bool Ledger::Compact()
{
    const int gen = generation_ + 1;
    json j;
    j["v"] = kSnapshotVersion;
    j["curve"] = kCurveVersion;
    j["rules"] = kRulesVersion;
    j["gen"] = gen;
    j["total"] = total_;
    j["peak"] = std::max(peak_, Level());
    j["newest_date"] = newest_date_;
    j["ids_hash"] = std::to_string(IdSetHash());
    json arr = json::array();
    for (const auto& e : order_) arr.push_back(json::parse(GrantLine(grants_.at(e))));
    j["grants"] = std::move(arr);
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (!WriteFileAtomic(dir_ / kSnapshotFile, j.dump(-1, ' ', false, json::error_handler_t::replace) + "\n")) return false;
    generation_ = gen;
    const fs::path ledger = dir_ / kLedgerFile;
    if (fs::exists(ledger, ec)) {
        fs::path bak = dir_ / (std::string(kLedgerFile) + "." + std::to_string(gen) + ".bak");
        fs::rename(ledger, bak, ec);
        if (ec) return false;   // the snapshot holds every line; the old lines read as duplicates until the next compaction
    }
    log_ = LineLog(ledger, false);
    lines_in_file_ = 0;
    return true;
}

} // namespace JStars::Profile::Xp
