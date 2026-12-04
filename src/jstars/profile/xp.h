// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// xp.h -- ENHANCEMENT (profile layer; research PLATFORM_FEATURES_SPEC 2.1-2.10, PROFILE_HUD_SPEC A2/A9): participation XP, the "Vol."
// profile rank, the level curve, level titles and the exactly-once XP ledger. Pure: the standard library and nlohmann json only.
// Host-tested by tests/xp_test.cpp (tools/profile/Test-Profile.ps1).
//
// XP is participation, never skill: it never moves the rating and the rating never moves it. XP is never removed. The shown rank is
// "Vol. n" (never just "Level": the game's own main menu already shows a level).
//
// Files, under one profile's folder:
//   xp.ledger              JSON lines, one per grant: {"e":event id,"k":kind,"xp":n,"r":rules version,"t":unix,"src":record id,
//                          "d":local date,"vs":versus key,"tr":trust}. "d", "vs" and "tr" are additions to the spec's line: the anti-farm
//                          day counters (A3, A4, the new-opponent cap) and the clock check (A7) are rebuilt from them, and the trust tier
//                          (PROFILE_HUD_SPEC) rides on every grant.
//   xp.snapshot.json       written every kCompactEvery lines through WriteFileAtomic: every grant so far (the id set must survive, or
//                          exactly-once would not), total, peak, generation, id-set hash. The old ledger then moves to xp.ledger.<n>.bak.
//   xp.peak.json           the highest Vol. ever shown (a curve change never lowers the shown rank).
//
// Exactly once: a grant whose event id is known is a no-op that returns the earlier grant. Ids are derived, never random. A torn last
// line (a crash in the middle of an append) is ignored on read; the same event is simply committed again with the same id.
#ifndef JSTARS_PROFILE_XP_H
#define JSTARS_PROFILE_XP_H

#include "match_record.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace JStars::Profile::Xp {

constexpr int kRulesVersion = 1;     // xpRules
constexpr int kCurveVersion = 1;     // curve
constexpr int kSnapshotVersion = 1;
constexpr int kCompactEvery = 500;
constexpr const char* kLedgerFile = "xp.ledger";
constexpr const char* kSnapshotFile = "xp.snapshot.json";
constexpr const char* kPeakFile = "xp.peak.json";

// ---- the curve (curve v1) --------------------------------------------------------------------------------------------------------------
// need(L) = 50 + 25 x (min(L, 60) - 1): XP from Vol. L to L+1; flat 1,525 from 60 on; uncapped.
int64_t Need(int level, int curve = kCurveVersion);
int64_t TotalFor(int level, int curve = kCurveVersion);     // total XP to reach Vol. L (T(1) = 0)
int LevelFor(int64_t total, int curve = kCurveVersion);

struct Progress {
    int level = 1;           // shown: max(curve level, peak)
    int64_t total = 0;
    int64_t into = 0;        // XP past the start of the shown level (0 when the peak holds the shown level above the curve)
    int64_t need = 0;        // XP from the shown level to the next
};
Progress ProgressFor(int64_t total, int peak = 1, int curve = kCurveVersion);
std::string VolLabel(int level);                        // "Vol. 12"
std::string ProgressLabel(const Progress& p);           // "1,234 / 1,350 to Vol. 13"
std::string Thousands(int64_t v);                       // 31850 -> "31,850"

// ---- titles and level rewards (PLATFORM_FEATURES_SPEC 2.8; names are drafts) ------------------------------------------------------------
struct LevelReward {
    int level = 0;
    std::string title;       // "" when this level gives no title
    std::string reward;
};
const std::vector<LevelReward>& RewardTable();          // levels 1..50
std::string Roman(int n);
std::string TitleAt(int level);                         // the newest title at or below level ("Volume Collector II" at 70)
std::vector<std::string> TitlesUpTo(int level);         // every title earned, oldest first
std::optional<LevelReward> NextReward(int level);       // the next row above level (beyond 50: the next "Volume Collector")

// ---- the rules (xpRules v1) ------------------------------------------------------------------------------------------------------------
struct Rules {
    int version = 1;
    int participation = 10;          // every mode but Ranked
    int participation_ranked = 15;
    int win_bonus = 5;
    int human_partner_bonus = 3;     // 2v2 with a human partner, folded into the match line (PROFILE_HUD_SPEC A2)
    int reconnect_bonus = 5;         // reconnected and finished, folded into the match line
    int daily_first = 20;
    int daily_first_win = 30;
    int fighter_first = 15;
    int mastery_star = 25;
    int pair_star = 15;
    std::array<int, 3> feat_tier = {50, 100, 200};
    int new_opponent = 10;
    int new_opponent_daily_max = 3;
    int rival_first_beaten = 25;
    int season_placed = 100;
    int season_claim = 200;
    int arcade_first_clear = 50;
    int arcade_later_clear = 20;
    int vr_first_clear = 20;
    int adventure_chapter = 50;
    int training_per_minute = 2;
    int training_max = 10;
    int64_t short_frames = 1350;     // A1: under 45 s of fight frames at 30 fps
    int short_participation = 2;
    int idle_active_permille = 400;  // A2: no input on more than 60 % of fight frames = active under 40 %
    int pair_daily_win_cap = 10;     // A3 / A4
};
const Rules& RulesFor(int version = kRulesVersion);     // unknown versions get the newest

// ---- the facts of one match, as XpFor sees them -------------------------------------------------------------------------------------
struct MatchFacts {
    std::string record_id;
    Mode mode = Mode::Unknown;
    Trust trust = Trust::Local;
    bool won = false, draw = false;
    std::string date;                    // local date at the result (LocalDate)
    int64_t t = 0;                       // Unix seconds
    std::optional<int64_t> fight_frames;
    std::optional<int> active_permille;
    std::vector<uint16_t> fighters;      // fighters the profile controlled
    std::string versus;                  // the opposing human's key: a local profile id offline (A3), an online id online (A4); "" = COM
    bool human_partner = false;
    bool reconnected = false;
    bool leaver = false;                 // A5: this profile quit / dropped
    bool opponent_left = false;          // A5: the stayer gets participation + win
    bool ineligible = false;             // A6
    bool disputed = false;               // A8
    bool never_counted = false;          // A9: replay, ghost playback, COM vs COM, demo, Guest
    bool no_result = false;              // desync
    std::string progress;                // course / mission / "<fingerprint>:<chapter>"
    bool cleared = false;
    std::optional<int64_t> training_ms;
    std::vector<std::pair<uint16_t, int64_t>> mastery_points;                         // fighter -> points after this match
    std::vector<std::pair<std::pair<uint16_t, uint16_t>, int64_t>> pair_points;       // pair -> points after this match
    std::string beaten_rival;            // online id of the rival this win beat ("" = none)
};

// The facts of a stored record. With `history` (holding the record), mastery after the match and the rival beaten are filled in.
MatchFacts FactsFromRecord(const MatchRecord& r, const RecordSet* history = nullptr);

struct Grant {
    std::string e;           // event id
    std::string k;           // kind
    int64_t xp = 0;
    int r = kRulesVersion;
    int64_t t = 0;
    std::string src;         // record id or "" for grants not tied to a match
    std::string d;           // local date ("" when not tied to a day)
    std::string vs;          // versus key on participation lines
    Trust tr = Trust::Local;
    bool operator==(const Grant&) const = default;
};
std::string GrantLine(const Grant& g);
std::optional<Grant> ParseGrantLine(std::string_view json);

// What the ledger knows that XpFor needs; Ledger::ContextFor builds it.
struct Context {
    std::function<const Grant*(std::string_view)> find;   // a known grant by event id, or nullptr
    int pair_matches_today = 0;     // earlier participation lines today with the same versus key (this record excluded)
    int new_opponents_today = 0;    // new-opponent grants already given today
    bool daily_paused = false;      // A7: the match's local date is before the newest date in the ledger
};

// The grants for one match under `rules`, in commit order. Pure: no grant whose id `ctx.find` knows is returned.
std::vector<Grant> XpFor(const MatchFacts& f, const Context& ctx, const Rules& rules = RulesFor());

// Grants not tied to one match.
Grant FeatGrant(std::string_view feat_id, int tier, int64_t t, const Rules& rules = RulesFor());   // "feat:<id>:<tier>", tier 1..3
Grant SeasonPlacedGrant(int season, int64_t t, const Rules& rules = RulesFor());
Grant SeasonClaimGrant(int season, int64_t t, const Rules& rules = RulesFor());

// ---- local dates ---------------------------------------------------------------------------------------------------------------------
using OffsetFn = std::function<int64_t(int64_t)>;   // seconds east of UTC in force at a UTC instant
int64_t SystemUtcOffset(int64_t utc);
std::string LocalDate(int64_t utc, const OffsetFn& offset = SystemUtcOffset);

// ---- the ledger --------------------------------------------------------------------------------------------------------------------
class Ledger {
public:
    explicit Ledger(std::filesystem::path profile_dir);

    struct LoadReport {
        size_t lines = 0, torn = 0, bad = 0, duplicates = 0, backups_read = 0;
        bool snapshot = false;       // a snapshot was read
        bool snapshot_bad = false;   // one exists but did not read; the .bak files were read instead
    };
    LoadReport Load();

    enum class Status : uint8_t { Granted = 0, Known, IoError, Invalid };
    struct AppendResult {
        Status status = Status::Invalid;
        Grant grant;                 // Known: the earlier grant
    };
    AppendResult Append(const Grant& g);
    // XpFor over the ledger's context, then every grant appended. Committing the same facts again grants nothing new.
    std::vector<AppendResult> Commit(const MatchFacts& f, const Rules& rules = RulesFor());
    Context ContextFor(const MatchFacts& f) const;

    bool Has(std::string_view e) const;
    const Grant* Find(std::string_view e) const;
    int64_t Total() const { return total_; }
    int64_t TotalFor(Trust t) const { return by_trust_[(size_t)t]; }
    int Level() const { return LevelFor(total_); }
    int ShownLevel() const { return std::max(Level(), peak_); }
    int Peak() const { return peak_; }
    Xp::Progress GetProgress() const { return ProgressFor(total_, peak_); }
    bool NoteShown(int level);       // the UI showed `level`: keep it as the peak (atomic write)
    const std::string& NewestDate() const { return newest_date_; }
    size_t Grants() const { return grants_.size(); }
    size_t LinesInFile() const { return lines_in_file_; }
    uint64_t IdSetHash() const;      // FNV-1a over the sorted ids, for drift checks

    bool Compact();                  // snapshot + move the ledger to .bak; false = nothing changed
    void SetCompactEvery(int n) { compact_every_ = n; }   // tests

private:
    void Index(const Grant& g);
    std::filesystem::path dir_;
    LineLog log_;
    std::unordered_map<std::string, Grant> grants_;
    std::vector<std::string> order_;
    int64_t total_ = 0;
    std::array<int64_t, kTrustCount> by_trust_{};
    int peak_ = 1;
    std::string newest_date_;
    std::map<std::string, int> pair_count_;     // date + "|" + versus -> participation lines
    std::map<std::string, int> new_opp_count_;  // date -> new-opponent grants
    size_t lines_in_file_ = 0;
    int compact_every_ = kCompactEvery;
    int generation_ = 0;
};

} // namespace JStars::Profile::Xp

#endif // JSTARS_PROFILE_XP_H
