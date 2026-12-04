// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// feats.h -- ENHANCEMENT (profile layer; research PROFILE_HUD_SPEC A4/A9, ONLINE_MENUS_SPEC 3.3, PLATFORM_FEATURES_SPEC 2.2): the
// data-driven feats catalogue (ids F001..F121 in the spec's families, tiers I / II / III), its evaluator over match records, feat sets
// that award titles, and exactly-once unlocks. Pure: the standard library and nlohmann json only. Host-tested by tests/feats_test.cpp.
//
// Files, under one profile's folder:
//   feats.ledger    JSON lines {"e":"feat:<id>:<tier>","t":unix,"rules_ver":n}; one line per tier ever reached, never removed
//   titles.ledger   JSON lines {"e":"title:<id>","t":unix,"from":"set:<set id>" | "vol:<level>"}
// Each tier also grants its one-time XP (+50 / +100 / +200) through the XP ledger under the same event id, so both stay exactly-once:
// a retried commit after a crash fills in only what is missing.
//
// Anti-farm (PROFILE_HUD_SPEC A4): only counted records, a known fight time of at least min_fight_s, never with an idle opponent; from
// the 11th match against the same opponent on one day a match counts half (count metrics). Feats are positive only. Training records
// count only for feats whose "where" names the training mode.
//
// Catalogue JSON (see feats_catalogue.json):
//   {"v":1, "rules":1, "min_fight_s":20, "same_opponent_full_weight":10,
//    "feats":[{"id":"F012","family":"Volume","name":"Winner","text":"...","metric":"count","where":{"result":"win"},
//              "tiers":[100,500,1000]}, ...],
//    "sets":[{"id":"spirit","title":"Never Gives Up","needs":[{"feat":"F022","tier":2}, ...]}, ...]}
// metric: count | distinct (of) | max_per (of) | best_streak (among, where) | max_streak_per (of, where) | max_distinct_per (of, count_of)
//         | sum_hours (of: fight | training) | best_run_weeks | mastery_count (stars) | feats_reached
// of / count_of: fighter | partner | partner_human | opponent | stage | pair | support | build | date | progress | mode
// where / among keys: mode [..], online, result, end [..], trust [..], my_points, their_points, min_fight_s, max_fight_s, partner_human,
//         four_humans, local_versus, local_two_humans, progress_cleared, reconnected, not_leaver, after_idle_days, revenge, rematch
// A set whose feats are not all in the catalogue yet is listed as pending and never completes.
#ifndef JSTARS_PROFILE_FEATS_H
#define JSTARS_PROFILE_FEATS_H

#include "match_record.h"
#include "xp.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace JStars::Profile::Feats {

constexpr int kCatalogueVersion = 1;
constexpr const char* kFeatsLedgerFile = "feats.ledger";
constexpr const char* kTitlesLedgerFile = "titles.ledger";

enum class Metric : uint8_t {
    Count = 0, Distinct, MaxPer, BestStreak, MaxStreakPer, MaxDistinctPer, SumHours, BestRunWeeks, MasteryCount, FeatsReached
};

struct Where {
    std::vector<Mode> modes;
    std::optional<bool> online;
    std::optional<Result> result;
    std::vector<EndKind> ends;
    std::vector<Trust> trusts;
    std::optional<int> my_points, their_points;
    std::optional<double> min_fight_s, max_fight_s;
    std::optional<bool> partner_human, four_humans, local_versus, local_two_humans, progress_cleared, reconnected, not_leaver, revenge,
        rematch;
    std::optional<int> after_idle_days;
    bool names_training = false;     // "mode" lists training
};

struct Feat {
    std::string id, family, name, text;
    Metric metric = Metric::Count;
    std::string of, count_of;
    Where where, among;
    int stars = 10;                  // mastery_count
    std::vector<int64_t> tiers;      // 1..3 ascending thresholds
};

struct SetNeed {
    std::string feat;
    int tier = 1;
};

struct FeatSet {
    std::string id, title;
    std::vector<SetNeed> needs;
    bool pending = false;            // a needed feat is not in the catalogue yet
};

struct Catalogue {
    int version = kCatalogueVersion;
    int rules = 1;                   // featRules
    double min_fight_s = 20.0;
    int same_opponent_full_weight = 10;
    std::vector<Feat> feats;
    std::vector<FeatSet> sets;
    const Feat* Find(std::string_view id) const;
};

// false + error for bad JSON, an unknown metric / key, a feat without tiers, tiers not ascending, a repeated id, or a newer "v".
bool LoadCatalogue(std::string_view json_text, Catalogue& out, std::string& error);
bool LoadCatalogueFile(const std::filesystem::path& file, Catalogue& out, std::string& error);

struct FeatProgress {
    std::string id;
    double value = 0;                // the metric's value (count metrics may be fractional: half weight)
    int tier = 0;                    // tiers reached by value (0..3)
    std::optional<int64_t> next;     // the next threshold, if any
};
std::vector<FeatProgress> Evaluate(const Catalogue& cat, const RecordSet& records);

// An exactly-once JSON-lines ledger of event ids (feats.ledger, titles.ledger). Torn last line ignored and repaired.
class EventLedger {
public:
    explicit EventLedger(std::filesystem::path file);
    size_t Load();                                       // returns the number of events
    bool Has(std::string_view e) const { return ids_.count(std::string(e)) != 0; }
    bool Append(std::string_view e, int64_t t, std::string_view extra_key, const std::string& extra_value);   // known = true, no write
    bool Append(std::string_view e, int64_t t, std::string_view extra_key, int extra_value);
    const std::set<std::string>& Ids() const { return ids_; }

private:
    bool Write(std::string_view e, const std::string& line);
    LineLog log_;
    std::set<std::string> ids_;
};

struct Unlock {
    std::string feat;
    int tier = 0;
    int64_t xp = 0;                  // the XP granted now (0 when the XP line already existed)
};

struct CommitReport {
    std::vector<Unlock> unlocked;    // tiers new to feats.ledger in this call
    std::vector<std::string> titles; // titles new to titles.ledger in this call
    bool io_error = false;           // something was not written; calling again finishes the job
};

class Book {
public:
    explicit Book(std::filesystem::path profile_dir);
    void Load();
    // Evaluates, then writes every reached tier not yet in feats.ledger (and its XP through `xp`), then the titles of completed sets.
    CommitReport Commit(const Catalogue& cat, const RecordSet& records, Xp::Ledger& xp, int64_t now);
    // Level titles into titles.ledger ("title:vol:<level>").
    std::vector<std::string> CommitLevelTitles(int level, int64_t now);
    int Tier(std::string_view feat) const;               // highest tier in feats.ledger (bound, never removed)
    bool HasTitle(std::string_view title_id) const;
    std::vector<std::string> CompletedSets(const Catalogue& cat) const;
    const EventLedger& Feats() const { return feats_; }
    const EventLedger& Titles() const { return titles_; }

private:
    EventLedger feats_;
    EventLedger titles_;
};

std::string FeatEvent(std::string_view feat, int tier);   // "feat:<id>:<tier>"

} // namespace JStars::Profile::Feats

#endif // JSTARS_PROFILE_FEATS_H
